#include "tol_overrides.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2_syscalls.h"
#include "ps2_ipu.h"
#include "ps2_recompiled_functions.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_pad_host.h"

#include <cstdio>
#include <atomic>
#include <chrono>
#include <fstream>
#include <iterator>
#include <map>
#include <thread>
#include <vector>

#ifdef TOL_HAS_SDLGPU
// TOL_HOST_MOVIE: host-side decode of MOVIE.AFS with the same FFmpeg the runtime already links. Frames are
// published to the SDL-GPU backend (tol_host_movie::publish, defined in sdlgpu_backend.cpp) and presented in
// place of the guest GS image while the movie is active. Decode only; the guest path is untouched.
#include <algorithm>
#include <cstdint>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>

namespace tol_host_movie
{
void publish(const std::uint8_t *rgba, std::uint32_t width, std::uint32_t height);
void clear();
// Present the newest frame on this thread through the SDL-GPU backend, with no guest GS state involved.
bool present();
} // namespace tol_host_movie
#endif

// Host-level scheduler counters, defined in EeScheduler.cpp at global scope. Reading them from a probe
// distinguishes "the guest thread is still being entered" from "the executor loop stopped turning".
extern std::atomic<uint64_t> g_eeRunLoopIterations;
extern std::atomic<uint64_t> g_eeProcessPendingEventsCount;
extern std::atomic<uint64_t> g_eeEnterGuestCount;
extern uint32_t g_lastDispatchPcs[32];
extern uint32_t g_lastDispatchCount;
extern int32_t g_lastDispatchTids[32];
extern uint32_t g_callRingSrc[16];
extern uint32_t g_callRingTgt[16];
extern uint32_t g_callRingCount;
extern int g_tolOrderArm;
extern uint32_t g_tolOrderSeen;
extern uint32_t g_tolOrderSrc[256];
extern uint32_t g_tolOrderTgt[256];
extern uint32_t g_tolOrderRa[256];
extern uint32_t g_tolOrderSp[256];
extern int32_t g_tolOrderKind[256];
extern uint64_t g_tolGuestTransfers;
// Defined in ps2_runtime.cpp: installed by the port while TOL_HOST_MOVIE presents a movie, so the present
// loop latches every iteration instead of only on a new guest VSync tick.
extern bool (*g_tolHostMovieActiveFn)();
// Defined in ps2_runtime.cpp: true once the host film has ended, for TOL_TRACE_EE_THREADS_AFTERFILM.
extern bool (*g_tolFilmEndedFn)();
// Defined in ps2_runtime.cpp: per-VBlank pump (TOL_TITLE_WAKE).
extern void (*g_tolPerVBlankFn)();
// Defined in ps2_runtime.cpp: the presenter the runtime calls while the movie is on screen.
extern bool (*g_tolHostMoviePresentFn)();

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// Cross-TU regime markers: defined here, printed by the runtime's TOL_TURN_COST line in ps2_runtime.cpp so the
// turn-cost split is always shown together with the guest's regime (loader TCB state + main-loop iterations).
namespace tol_state
{
    uint64_t g_mainLoopIters = 0u;
    uint32_t g_loaderState = 0xFFFFFFFFu;
    uint32_t g_loaderChan = 0xFFFFFFFFu;
    uint32_t g_loaderAlive = 0xFFFFFFFFu;
}

// VBlank event counter owned by EeScheduler.cpp.
extern std::atomic<uint64_t> g_tolVBlankTicks;
// Movie-stage update counter (TOL_SAMPLE_MOVIE sampler in EeScheduler::run).
extern std::atomic<uint64_t> g_tolMovieUpdateTicks;
// memset traffic counters owned by EeScheduler.cpp, aggregated per second there.
extern std::atomic<uint64_t> g_tolMemsetCalls;
extern std::atomic<uint64_t> g_tolMemsetBytes;

namespace
{
    // TOL_HOST_MOVIE: set when the game opens its movie index (MOVIE.MBS). It is kept for the
    // TOL_HOST_MOVIE_EARLY=1 override only - it fires during boot, before the logo cards, so by default the
    // host movie waits for gMovieLoaderBuilt instead.
    std::atomic<bool> gHostMovieRequested{false};
    // True while a host movie frame is being published/presented, so the runtime presents at host rate.
    std::atomic<bool> gHostMovieActive{false};
    // Set when the host decoder reaches the end of the film (TOL_BOOT_DONE experiment: the guest's
    // asynchronous "TTL LOOP" completion never arrives in the port, so the boot loader re-creates unit 1
    // instead of leaving the loop).
    std::atomic<bool> gHostMovieEnded{false};
    // Set only when the host decoder actually clears (real film EOF, after the 2 s early release above).
    std::atomic<bool> gHostMovieCleared{false};
    // TOL_TITLE_AFTER_EOF=1 (experiment): start/drive the title chain only after the real EOF instead of
    // during the final 2 s window while the host movie is still on screen.
    inline bool tolTitlePhaseActive()
    {
        static const bool sAfterEof = std::getenv("TOL_TITLE_AFTER_EOF") != nullptr;
        return sAfterEof ? gHostMovieCleared.load(std::memory_order_relaxed)
                         : gHostMovieEnded.load(std::memory_order_relaxed);
    }
    // The thread that parked in the unit-start's frame task (0x19A1A0 sets 0x39431C=1 then SleepThread), and
    // the manager's busy word (0x3B9A34) that the stream service walk checks.
    std::atomic<int32_t> gBusySleeperTid{0};
    // The movie-stage object's scene manager (see movieUpdateGuard), for the TOL_TITLE_CHAIN experiment.
    std::atomic<uint32_t> gMovieSceneManager{0u};
    std::atomic<bool> gTitleChainQueued{false};
    // TOL_MOVIE_SHOW_FIX: the movie-stage node's show/start callback (vtable+8, FUN_002062A0) is never
    // dispatched by the port's node machinery. Queue it once via a real scheduler invocation and hold the
    // stage's done test false until it has run, instead of calling it synchronously from a wrapper (which
    // corrupts the active guest stack frame).
    std::atomic<bool> gMovieShowQueued{false};
    std::atomic<bool> gMovieShowRan{false};
    // The guest address of the boot loader's "TTL LOOP" state word, captured from FUN_00204690's own argument
    // (do not assume the object address).
    std::atomic<uint32_t> gLoaderStateAddr{0u};
    // TOL_HOST_MOVIE: ON by default. The guest's own CRI/VDEC playback never completes in this port (see
    // PS2_PROJECT_STATE 212.16-212.24), so leaving it off means the intro does not render at all. Set
    // TOL_HOST_MOVIE=0 (or off/false/no) to fall back to the guest path.
    bool hostMovieEnabled()
    {
        static const bool enabled = [] {
            const char *value = std::getenv("TOL_HOST_MOVIE");
            if (value == nullptr || *value == '\0')
                return true;
            return !(value[0] == '0' || value[0] == 'n' || value[0] == 'N' || value[0] == 'f' || value[0] == 'F');
        }();
        return enabled;
    }

    // Shared timeline counters. Every probe stamps these, so submits, polls and frames sit on one axis.
    uint32_t gFrameTicks = 0u;
    // Cross-probe counters (see loaderStepProbe / fadeProbe / the [tcb4] sample in orderDispAProbe).
    uint64_t gLoaderStepCalls = 0u;
    uint64_t gFadeCalls = 0u;

    // ---------------------------------------------------------------------------------------------------------
    // NATIVE SIF RPC (the game's own libsif is statically linked, so its API entry points are guest code)
    //
    // Tales of Legendia carries libsif inside SLUS_212.01: sceSifBindRpc at 0x00118448 and sceSifCallRpc at
    // 0x00118628. Both send a SIF command to the IOP and block on a semaphore that only the IOP's reply would
    // signal, and this runtime has no IOP command channel behind the register file, so the main thread blocked
    // there forever (ee-dispatches=44 per 300 frames, transfers=0 draws=0).
    //
    // The runtime already implements these two services for titles that *import* libsif (ps2_syscalls::SifBindRpc
    // / SifCallRpc, which route through PS2IopTransport and the native IOP). Their argument conventions are the
    // SDK's, so substituting them for the guest's copies keeps every caller above them - the game's loadfile and
    // iopheap layers - unchanged while making the calls complete synchronously instead of waiting for a reply
    // that cannot arrive.
    constexpr uint32_t kGuestSifBindRpc = 0x00118448u;
    constexpr uint32_t kGuestSifCallRpc = 0x00118628u;
    // RPC sid of the IOP's loadfile service, which is what the game's module loader talks to.
    constexpr uint32_t kLoadFileSid = 0x80000006u;
    // The game's loadfile client requests: 0xFF initialises, anything else names a module to load.
    constexpr uint32_t kLoadFileInitFunction = 0xFFu;
    // Version string the game expects back from the loadfile init ("3000", i.e. IOPRP300).
    constexpr uint32_t kLoadFileVersion3000 = 0x30303033u; // '3','0','0','0' little-endian
    // Loadfile request layout: { argLen, 0, path[0xFC], args[] }.
    constexpr uint32_t kLoadFilePathOffset = 8u;
    constexpr uint32_t kLoadFileArgsOffset = 8u + 0xFCu;

    // The game's own IOP file server (sid 0x80000597), used by its DVCI/HTCI layer.
    //
    // FUN_00101a60 opens through it: client 0x3DBA80, fn 0, a 300-byte request whose path sits at +0x24,
    // and a 4-byte reply. The IOP writes the file handle into the request's first word as well as
    // returning it, and fills stat words at +0x08/+0x10/+0x18/+0x20 (unused by the caller on the DVCI
    // path). Reads are asynchronous calls on a second client (fn 1, mode 1), so they are not handled here
    // yet - an unsupported function answers "not found" rather than pretending to succeed.
    constexpr uint32_t kGameFileSid = 0x80000597u;
    constexpr uint32_t kGameFileOpenFunction = 0u;
    constexpr uint32_t kGameFilePathOffset = 0x24u;

    constexpr int kMaxGameFiles = 32;
    // The server is SECTOR-addressed, not handle-addressed. Its open returns a BASE SECTOR (word 0 of the
    // reply) and every read names an absolute sector, `base + position`; the ADXF/CRI file device does exactly
    // that arithmetic itself (FUN_001AD850: `offset = entry[+0x20] + entry[+0xC]`, then FUN_001ab4f8 passes it
    // as the first argument of FUN_001029a8). Handing out consecutive small handles made `base + position`
    // walk into the NEXT file's handle (2 -> 3 -> 4 ...), so block 1 of an archive was served from another
    // archive and block 3 fell off the table entirely, which the SJRBF request machine reports as state 9 and
    // the DVCI completion poll latches as device state 3 - the "stream never completes" wall.
    //
    // Bases are therefore one stride apart. The stride must exceed the largest archive in sectors
    // (MOVIE.AFS = 436,462), so 0x100000 sectors (2 GiB) is comfortable and 32 slots cannot overflow.
    constexpr uint32_t kGameFileBaseStride = 0x00100000u;
    uint32_t gGameFileHandle[kMaxGameFiles] = {};
    std::FILE *gGameFileStream[kMaxGameFiles] = {};
    uint64_t gGameFileSize[kMaxGameFiles] = {};

    // Opens through the same path translation the runtime's fileio stubs use, so "\AFS\FLIST.DIR;1"
    // lands on cdRoot + AFS/FLIST.DIR with the ISO version suffix stripped. The path was never the
    // problem: the open used to fail because this service had no implementation at all.
    uint32_t openGameFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t pathAddress)
    {
        std::string guestPath;
        for (uint32_t i = 0; i < 256u; ++i)
        {
            const uint8_t byte = runtime->Load8(rdram, ctx, pathAddress + i);
            if (byte == 0u)
                break;
            guestPath.push_back(static_cast<char>(byte));
        }
        if (guestPath.empty())
            return 0u;

        const std::string hostPath = translatePs2Path(guestPath.c_str());
        const bool trace = std::getenv("TOL_TRACE_FILEIO") != nullptr;
        if (hostPath.empty())
        {
            if (trace)
                std::fprintf(stderr, "[fileio] gamefile open '%s' -> FAILED (no translation)\n", guestPath.c_str());
            return 0u;
        }

        std::FILE *stream = std::fopen(hostPath.c_str(), "rb");
        if (stream == nullptr)
        {
            if (trace)
                std::fprintf(stderr, "[fileio] gamefile open '%s' -> '%s' FAILED (missing)\n", guestPath.c_str(),
                             hostPath.c_str());
            return 0u;
        }

        for (int i = 0; i < kMaxGameFiles; ++i)
        {
            if (gGameFileHandle[i] == 0u)
            {
                gGameFileHandle[i] = static_cast<uint32_t>(i + 1) * kGameFileBaseStride;
                gGameFileStream[i] = stream;
                gGameFileSize[i] = 0u;
                if (std::fseek(stream, 0, SEEK_END) == 0)
                {
                    const long size = std::ftell(stream);
                    if (size > 0)
                        gGameFileSize[i] = static_cast<uint64_t>(size);
                }
                std::fseek(stream, 0, SEEK_SET);
                if (trace)
                    std::fprintf(stderr, "[fileio] gamefile open '%s' -> '%s' ok, %llu bytes (base sector 0x%X)\n",
                                 guestPath.c_str(), hostPath.c_str(),
                                 static_cast<unsigned long long>(gGameFileSize[i]), gGameFileHandle[i]);
                return gGameFileHandle[i];
            }
        }
        std::fclose(stream);
        return 0u;
    }

    // The game's file *data* service (sid 0x80000595, client 0x3863D0): FUN_00101d80 binds it and waits
    // for its bound flag, FUN_00101ed8 asks it for state (fn 0xE), and FUN_001029a8 reads through it
    // (fn 1, mode 1, request {handle, blocks, buffer, info[3], desc, countOut}).
    //
    // The real service answers asynchronously through an end callback whose reply descriptor layout is not
    // derivable from this side, so the read is completed in place instead: the bytes land directly in the
    // caller's cached buffer (where DVCI parses from), the count-out word the request points at is filled,
    // and the busy flag the poll loop watches is cleared - the state the completion would leave behind.
    constexpr uint32_t kGameDataSid = 0x80000595u;
    constexpr uint32_t kGameDataStateFunction = 0x0Eu;
    constexpr uint32_t kGameDataReadFunction = 0x1u;
    constexpr uint32_t kGameDataBusyFlag = 0x00385234u;
    // The I/O mutex the open and read paths take with PollSema. FUN_001029a8 takes it and leaves it held
    // for the completion to release, so a read that never completes also never unlocks the file layer.
    constexpr uint32_t kGameIoSema = 0x00385228u;
    constexpr uint32_t kGameDataBlockShift = 11u;  // blocks << 11 for info[2] == 0
    constexpr uint32_t kGameDataBlockStrideA = 0x918u;
    constexpr uint32_t kGameDataBlockStrideB = 0x924u;

    int gameFileSlot(uint32_t handle)
    {
        for (int i = 0; i < kMaxGameFiles; ++i)
        {
            if (gGameFileHandle[i] == handle)
                return i;
        }
        return -1;
    }

    void completeGameIo(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t countOut, uint32_t bytes)
    {
        if (countOut != 0u)
        {
            runtime->Store32(rdram, ctx, countOut, bytes);
        }
        runtime->Store32(rdram, ctx, kGameDataBusyFlag, 0u);
    }

    // Releases the I/O mutex the read path left held, the way its completion callback would.
    void releaseGameIoLock(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t sema = runtime->Load32(rdram, ctx, kGameIoSema);
        if (sema == 0u)
            return;
        const uint32_t savedA0 = GPR_U32(ctx, 4);
        const uint32_t savedV0 = GPR_U32(ctx, 2);
        SET_GPR_U32(ctx, 4, sema);
        ps2_syscalls::SignalSema(rdram, ctx, runtime);
        SET_GPR_U32(ctx, 4, savedA0);
        SET_GPR_U32(ctx, 2, savedV0);
    }

    // FUN_00118828 (the guest's libsif "is this client busy?" check) reads client[0] as a header pointer and
    // tests header[0x10] bit 0. The native overrides below replace the guest's sceSifCallRpc, so nothing
    // clears that bit after a completed read; the CRI completion poll then sleeps DelayThread(4000) forever.
    // Clear it on the same path that already completes the request.
    void clearGuestRpcBusy(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t client)
    {
        if (client < 0x00100000u || client >= 0x02000000u)
            return;
        const uint32_t header = runtime->Load32(rdram, ctx, client);
        if (header < 0x00100000u || header >= 0x02000000u)
            return;
        const uint32_t flags = runtime->Load32(rdram, ctx, header + 0x10u);
        runtime->Store32(rdram, ctx, header + 0x10u, flags & ~1u);
    }

    uint32_t gGameFileReadCount = 0u;

    // fn 1: {handle, blocks, buffer, info[0], info[1], info[2], desc, countOut}
    bool gameFileRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t request)
    {        if (request == 0u)
            return false;
        const bool timing = std::getenv("TOL_TRACE_FILEIO_TIME") != nullptr;
        const auto entryTime = std::chrono::steady_clock::now();
        const uint32_t sector = runtime->Load32(rdram, ctx, request + 0x00u);
        const uint32_t blocks = runtime->Load32(rdram, ctx, request + 0x04u);
        const uint32_t buffer = runtime->Load32(rdram, ctx, request + 0x08u);
        const uint8_t blockMode = runtime->Load8(rdram, ctx, request + 0x0Eu);
        const uint32_t countOut = runtime->Load32(rdram, ctx, request + 0x14u);

        // The first word is an absolute sector: the open's base plus the caller's position. Resolve it to the
        // file whose [base, base + size) contains it, and read from that sector onward.
        int slot = -1;
        uint32_t sectorOffset = 0u;
        for (int i = 0; i < kMaxGameFiles; ++i)
        {
            if (gGameFileHandle[i] == 0u)
                continue;
            const uint32_t base = gGameFileHandle[i];
            const uint64_t sectors = (gGameFileSize[i] + 0x7FFu) >> 11;
            if (sector >= base && static_cast<uint64_t>(sector - base) < (sectors == 0u ? 1u : sectors))
            {
                slot = i;
                sectorOffset = sector - base;
                break;
            }
        }
        if (slot < 0 || buffer == 0u)
        {
            if (std::getenv("TOL_TRACE_DVCI") != nullptr || std::getenv("TOL_TRACE_FILEIO") != nullptr)
            {
                std::fprintf(stderr, "[fileio] gamefile read sector 0x%X REJECTED (no file, buffer=0x%08X)\n", sector,
                             buffer);
            }
            return false;
        }

        uint32_t size = blocks << kGameDataBlockShift;
        if (blockMode == 1u)
            size = blocks * kGameDataBlockStrideA;
        else if (blockMode >= 2u)
            size = blocks * kGameDataBlockStrideB;

        const uint64_t offset = static_cast<uint64_t>(sectorOffset) << kGameDataBlockShift;
        const uint32_t remaining =
            gGameFileSize[slot] > offset ? static_cast<uint32_t>(gGameFileSize[slot] - offset) : 0u;
        if (size > remaining)
            size = remaining;

        // Reuse one buffer: this is called per sector during streaming, and a fresh vector per 2 KiB block is
        // pure allocator churn.
        static thread_local std::vector<uint8_t> data;
        data.resize(size);
        size_t read = 0u;
        const auto beforeRead = std::chrono::steady_clock::now();
        if (size != 0u)
        {
            if (std::fseek(gGameFileStream[slot], static_cast<long>(offset), SEEK_SET) != 0)
                return false;
            read = std::fread(data.data(), 1, size, gGameFileStream[slot]);
        }
        const auto afterRead = std::chrono::steady_clock::now();
        // The streaming buffer is ordinary EE RAM; copy it in one shot instead of 2048 Store8 calls.
        const uint32_t physical = buffer & 0x1FFFFFFFu;
        const bool bulkCopy = read != 0u && physical < 0x02000000u && read <= 0x02000000u - physical;
        if (bulkCopy)
        {
            std::memcpy(rdram + physical, data.data(), read);
        }
        else
        {
            for (size_t i = 0; i < read; ++i)
            {
                runtime->Store8(rdram, ctx, buffer + static_cast<uint32_t>(i), data[i]);
            }
        }
        const auto afterCopy = std::chrono::steady_clock::now();
        completeGameIo(runtime, rdram, ctx, countOut, static_cast<uint32_t>(read));
        releaseGameIoLock(rdram, ctx, runtime);
        ++gGameFileReadCount;
        if (timing)
        {
            static uint32_t sTimingLogs = 0u;
            if (sTimingLogs < 64u)
            {
                ++sTimingLogs;
                auto us = [](auto from, auto to)
                { return std::chrono::duration<double, std::micro>(to - from).count(); };
                std::fprintf(stderr,
                             "[fileio-time] sector=0x%X bytes=%zu read=%.1fus copy=%.1fus total=%.1fus\n", sector,
                             read, us(beforeRead, afterRead), us(afterRead, afterCopy), us(entryTime, afterCopy));
            }
        }
        if (std::getenv("TOL_TRACE_FILEIO") != nullptr)
        {
            std::fprintf(stderr, "[fileio] gamefile read sector 0x%X (file slot %d +%u) %zu/%u bytes at 0x%08X\n",
                         sector, slot, sectorOffset, read, size, buffer);
        }
        return true;
    }

    // IxAudio's server, sid 0x90000200. IXAUDIO.IRX registers it, but its DTX create (fn 0x002) and PS2RNA
    // create (fn 0x408) return 0 unless the module's full state machine has been driven, and the game uses
    // those replies as object handles. Supply the handles the game's SJX/CRI layers need; the rest reply 0.
    // Audio is not produced, but the loading sequence no longer dead-ends on a zero handle.
    constexpr uint32_t kIxAudioSid = 0x90000200u;
    constexpr uint32_t kIxAudioHandleFunctions[] = {0x002u, 0x400u, 0x408u, 0x422u};
    uint32_t gIxAudioNextHandle = 1u;

    // The pad/memory-card service the init step polls used to be answered natively (sid 0x80000593). It is
    // the game's cdvd/pad service and is now served by cdvdfsv on the IOP; see tolSifCallRpc.

    // ioman (sid 0x80000001): the game's sceSifInitIoman (FUN_00119568) binds it and sends fn 0xFF with an
    // 8-byte request of two pointers, expecting an 8-byte reply. The IOPRP image's IOMAN module does not
    // register the server here (it wants the real sifman), so the init is answered natively. Reply word 1 is
    // compared against 2 to enable a newer capability path, which this runtime does not provide.
    constexpr uint32_t kIomanSid = 0x80000001u;
    constexpr uint32_t kIomanInitFunction = 0xFFu;
    // Version string the game accepts ("3000", the IOP image it boots); "...." is the other known value.
    constexpr uint32_t kIomanVersion3000 = 0x30303033u;

    // IOP->EE SIF command delivery for this title.
    //
    // The game carries its own libsif: sceSifInit (FUN_00117540) sets up a receive buffer whose first byte is
    // the packet size and registers FUN_00117AA8 as the DMAC channel-5 handler that drains it and dispatches
    // by cid through the table at 0x3DEDC0. Nothing in this runtime ever produced such a command, so every
    // handler the game registers through its own sceSifAddCmdHandler was dead code - including ioman's
    // 0x80000011 (request completion) and 0x80000013 (registered callback dispatch).
    constexpr uint32_t kSifRxBuffer = 0x003DECC0u;
    constexpr uint32_t kSifRxHandler = 0x00117AA8u;
    constexpr uint32_t kSifCmdHeaderSize = 0x10u;

    // Builds one SIF command packet in the guest's receive buffer and runs the guest's receive handler, the
    // way the DMAC interrupt would. Returns false when the title's SIF layer is not up yet.
    bool deliverSifCommand(uint8_t *rdram,
                           R5900Context *ctx,
                           PS2Runtime *runtime,
                           uint32_t cid,
                           const uint32_t *payload,
                           uint32_t payloadBytes)
    {
        PS2Runtime::RecompiledFunction handler = runtime->lookupFunction(kSifRxHandler);
        if (handler == nullptr)
        {
            return false;
        }
        // The buffer pointer lives at 0x3DED98; sceSifInit writes it. Zero means the layer is not up.
        const uint32_t buffer = runtime->Load32(rdram, ctx, 0x003DED98u);
        if (buffer == 0u)
        {
            return false;
        }
        const uint32_t total = kSifCmdHeaderSize + payloadBytes;
        runtime->Store32(rdram, ctx, buffer + 0x00u, total); // size; the low byte is what the handler reads
        runtime->Store32(rdram, ctx, buffer + 0x04u, 0u);    // dest
        runtime->Store32(rdram, ctx, buffer + 0x08u, cid);
        runtime->Store32(rdram, ctx, buffer + 0x0Cu, 0u);
        for (uint32_t index = 0; index < payloadBytes; ++index)
        {
            const uint32_t word = payload[index / 4u];
            runtime->Store8(rdram, ctx, buffer + kSifCmdHeaderSize + index,
                            static_cast<uint8_t>((word >> ((index % 4u) * 8u)) & 0xFFu));
        }
        handler(rdram, ctx, runtime);
        return true;
    }

    // ioman file calls (sid 0x80000001), completed synchronously.
    //
    // The game's wrappers are asynchronous by design: the RPC returns a status, then the IOP sends SIF command
    // 0x80000011 whose handler fills the request record and signals the semaphore the caller is about to wait
    // on. Doing the I/O here, writing the result where the caller reads it and signalling that semaphore gives
    // the caller exactly the same values without the round trip.
    //
    //   fn 0 open   0x418 bytes {sema, resultPtr, 4, flags, mode, path[0x400]}  -> result[0] = fd
    //   fn 1 close  0x14  bytes {sema, resultPtr, 4, fd}                        -> result[0] = 0
    //   fn 2 read   0x20  bytes {sema, resultPtr, 4, fd, buffer, size}          -> result[0] = bytes read
    //   fn 4 lseek  0x1C  bytes {sema, resultPtr, 4, fd, offset, whence}        -> result[0] = position
    constexpr uint32_t kIomanOpen = 0u;
    constexpr uint32_t kIomanClose = 1u;
    constexpr uint32_t kIomanRead = 2u;
    constexpr uint32_t kIomanLseek = 4u;
    // The result pointer sits at +0x04 (the request words are sema, resultPtr, 4, fd, ...); writing it to
    // +0x08 instead put the fd at address 4 and the caller read garbage from its own stack.
    constexpr uint32_t kIomanResultOffset = 0x04u;
    constexpr uint32_t kIomanFdOffset = 0x0Cu;
    constexpr uint32_t kIomanBufferOffset = 0x10u;
    constexpr uint32_t kIomanSizeOffset = 0x14u;
    constexpr uint32_t kIomanPathOffset = 0x14u;

    constexpr int kMaxIomanFiles = 16;
    uint32_t gIomanFd[kMaxIomanFiles] = {};
    std::FILE *gIomanStream[kMaxIomanFiles] = {};
    uint64_t gIomanSize[kMaxIomanFiles] = {};
    uint32_t gIomanNextFd = 3u; // 0..2 are the standard streams

    int iomanSlot(uint32_t fd)
    {
        for (int i = 0; i < kMaxIomanFiles; ++i)
        {
            if (gIomanFd[i] == fd)
                return i;
        }
        return -1;
    }

    void signalGuestSema(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t sema)
    {
        if (sema == 0u || sema > 0xFFFFu)
            return;
        const uint32_t savedA0 = GPR_U32(ctx, 4);
        const uint32_t savedV0 = GPR_U32(ctx, 2);
        SET_GPR_U32(ctx, 4, sema);
        ps2_syscalls::SignalSema(rdram, ctx, runtime);
        SET_GPR_U32(ctx, 4, savedA0);
        SET_GPR_U32(ctx, 2, savedV0);
    }

    // Runs one ioman call. Returns false when the function is not one of the four above.
    bool handleIomanFileCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t function,
                             uint32_t request, uint32_t receiveBuffer, uint32_t receiveSize)
    {
        if (request == 0u)
            return false;
        const uint32_t sema = runtime->Load32(rdram, ctx, request);
        const uint32_t resultPtr = runtime->Load32(rdram, ctx, request + kIomanResultOffset);
        const uint32_t fd = runtime->Load32(rdram, ctx, request + kIomanFdOffset);
        int32_t result = -1;

        if (function == kIomanOpen)
        {
            std::string guestPath;
            for (uint32_t i = 0; i < 0x400u; ++i)
            {
                const uint8_t byte = runtime->Load8(rdram, ctx, request + kIomanPathOffset + i);
                if (byte == 0u)
                    break;
                guestPath.push_back(static_cast<char>(byte));
            }
            if (guestPath.find("MOVIE.MBS") != std::string::npos)
                gHostMovieRequested.store(true, std::memory_order_relaxed);
            const std::string hostPath = guestPath.empty() ? std::string() : translatePs2Path(guestPath.c_str());
            std::FILE *stream = hostPath.empty() ? nullptr : std::fopen(hostPath.c_str(), "rb");
            if (stream != nullptr)
            {
                for (int i = 0; i < kMaxIomanFiles; ++i)
                {
                    if (gIomanFd[i] == 0u)
                    {
                        gIomanFd[i] = gIomanNextFd++;
                        gIomanStream[i] = stream;
                        gIomanSize[i] = 0u;
                        if (std::fseek(stream, 0, SEEK_END) == 0)
                        {
                            const long size = std::ftell(stream);
                            if (size > 0)
                                gIomanSize[i] = static_cast<uint64_t>(size);
                        }
                        std::fseek(stream, 0, SEEK_SET);
                        result = static_cast<int32_t>(gIomanFd[i]);
                        break;
                    }
                }
                if (result < 0)
                    std::fclose(stream);
            }
            if (std::getenv("TOL_TRACE_FILEIO") != nullptr)
            {
                std::fprintf(stderr, "[fileio] ioman open '%s' -> '%s' %s (fd %d)\n", guestPath.c_str(),
                             hostPath.c_str(), result >= 0 ? "ok" : "FAILED", result);
            }
        }
        else if (function == kIomanClose)
        {
            const int slot = iomanSlot(fd);
            if (slot >= 0)
            {
                std::fclose(gIomanStream[slot]);
                gIomanFd[slot] = 0u;
                gIomanStream[slot] = nullptr;
                result = 0;
            }
        }
        else if (function == kIomanRead)
        {
            const int slot = iomanSlot(fd);
            const uint32_t buffer = runtime->Load32(rdram, ctx, request + kIomanBufferOffset);
            const uint32_t size = runtime->Load32(rdram, ctx, request + kIomanSizeOffset);
            if (slot >= 0 && buffer != 0u && size != 0u)
            {
                std::vector<uint8_t> data(size);
                const size_t read = std::fread(data.data(), 1, size, gIomanStream[slot]);
                for (size_t i = 0; i < read; ++i)
                {
                    runtime->Store8(rdram, ctx, buffer + static_cast<uint32_t>(i), data[i]);
                }
                result = static_cast<int32_t>(read);
                if (std::getenv("TOL_TRACE_FILEIO") != nullptr)
                {
                    static uint32_t sReads = 0u;
                    if (sReads < 32u)
                    {
                        ++sReads;
                        std::fprintf(stderr, "[fileio] ioman read fd=%u buf=0x%08X size=%u -> %zu\n", fd, buffer,
                                     size, read);
                    }
                }
            }
            else if (slot >= 0)
            {
                result = 0;
            }
            else if (std::getenv("TOL_TRACE_FILEIO") != nullptr)
            {
                // A read on a handle this table never issued: the ADXF/CRI reader opens through the game's own
                // file server (sid 0x80000597), whose handles live in a different table, so answering -1 here
                // makes the container read return no bytes and the AFS header check fail downstream.
                static uint32_t sUnknown = 0u;
                if (sUnknown < 32u)
                {
                    ++sUnknown;
                    std::fprintf(stderr, "[fileio] ioman read fd=%u -> unknown fd (not opened here)\n", fd);
                }
            }
        }
        else if (function == kIomanLseek)
        {
            const int slot = iomanSlot(fd);
            const int32_t offset = static_cast<int32_t>(runtime->Load32(rdram, ctx, request + kIomanBufferOffset));
            const uint32_t whence = runtime->Load32(rdram, ctx, request + kIomanSizeOffset);
            if (slot >= 0)
            {
                const int origin = whence == 1u ? SEEK_CUR : (whence == 2u ? SEEK_END : SEEK_SET);
                if (std::fseek(gIomanStream[slot], offset, origin) == 0)
                {
                    const long position = std::ftell(gIomanStream[slot]);
                    result = position < 0 ? -1 : static_cast<int32_t>(position);
                }
            }
            if (std::getenv("TOL_TRACE_FILEIO") != nullptr)
            {
                static uint32_t sSeeks = 0u;
                if (sSeeks < 32u)
                {
                    ++sSeeks;
                    std::fprintf(stderr, "[fileio] ioman lseek fd=%d off=%d whence=%u -> %d%s\n", static_cast<int>(fd),
                                 static_cast<int>(offset), whence, result, slot >= 0 ? "" : " (unknown fd)");
                }
            }
        }
        else
        {
            return false;
        }

        if (resultPtr != 0u)
        {
            runtime->Store32(rdram, ctx, resultPtr, static_cast<uint32_t>(result));
        }
        if (receiveBuffer != 0u && receiveSize >= 4u)
        {
            runtime->Store32(rdram, ctx, receiveBuffer, 1u); // accepted: the caller waits on the semaphore
        }
        signalGuestSema(rdram, ctx, runtime, sema);
        return true;
    }

    // Bind is per client, and the call only carries the client pointer, so the sid is remembered here.
    constexpr int kMaxRpcClients = 16;
    uint32_t gRpcClientAddr[kMaxRpcClients] = {};
    uint32_t gRpcClientSid[kMaxRpcClients] = {};
    int gRpcClientCount = 0;

    void rememberRpcClient(uint32_t client, uint32_t sid)
    {
        for (int i = 0; i < gRpcClientCount; ++i)
        {
            if (gRpcClientAddr[i] == client)
            {
                gRpcClientSid[i] = sid;
                return;
            }
        }
        if (gRpcClientCount < kMaxRpcClients)
        {
            gRpcClientAddr[gRpcClientCount] = client;
            gRpcClientSid[gRpcClientCount] = sid;
            ++gRpcClientCount;
        }
    }

    uint32_t rpcClientSid(uint32_t client)
    {
        for (int i = 0; i < gRpcClientCount; ++i)
        {
            if (gRpcClientAddr[i] == client)
                return gRpcClientSid[i];
        }
        return 0u;
    }

    // Runs the runtime's module loader for a path already sitting in guest memory, leaving the current
    // context's registers untouched so the RPC caller never sees the synthetic call.
    int32_t loadModuleFromGuestMemory(uint8_t *rdram,
                                      R5900Context *ctx,
                                      PS2Runtime *runtime,
                                      uint32_t pathAddress,
                                      uint32_t argLength,
                                      uint32_t argsAddress)
    {
        const uint32_t savedA0 = GPR_U32(ctx, 4);
        const uint32_t savedA1 = GPR_U32(ctx, 5);
        const uint32_t savedA2 = GPR_U32(ctx, 6);
        const uint32_t savedV0 = GPR_U32(ctx, 2);

        SET_GPR_U32(ctx, 4, pathAddress);
        SET_GPR_U32(ctx, 5, argLength);
        SET_GPR_U32(ctx, 6, argsAddress);
        ps2_syscalls::SifLoadModule(rdram, ctx, runtime);
        const int32_t moduleId = static_cast<int32_t>(GPR_U32(ctx, 2));

        SET_GPR_U32(ctx, 4, savedA0);
        SET_GPR_U32(ctx, 5, savedA1);
        SET_GPR_U32(ctx, 6, savedA2);
        SET_GPR_U32(ctx, 2, savedV0);
        return moduleId;
    }

    bool traceRpcEnabled()
    {
        static const bool enabled = std::getenv("TOL_TRACE_RPC") != nullptr;
        return enabled;
    }

    void tolSifBindRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (traceRpcEnabled())
        {
            static uint32_t sLogs = 0u;
            if (sLogs < 64u)
            {
                ++sLogs;
                std::fprintf(stderr, "[rpc] bind client=0x%08X sid=0x%08X mode=0x%X\n", GPR_U32(ctx, 4),
                             GPR_U32(ctx, 5), GPR_U32(ctx, 6));
            }
        }
        rememberRpcClient(GPR_U32(ctx, 4), GPR_U32(ctx, 5));
        ps2_syscalls::SifBindRpc(rdram, ctx, runtime);
    }

    void tolSifCallRpcBody(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t client = GPR_U32(ctx, 4);
        const uint32_t function = GPR_U32(ctx, 5);
        const uint32_t sendBuffer = GPR_U32(ctx, 7);
        const uint32_t sendSize = GPR_U32(ctx, 8);
        const uint32_t receiveBuffer = GPR_U32(ctx, 9);
        const uint32_t receiveSize = GPR_U32(ctx, 10);
        const uint32_t sid = rpcClientSid(client);

        if (traceRpcEnabled())
        {
            static uint32_t sLogs = 0u;
            if (sLogs < 4000u)
            {
                ++sLogs;
                std::fprintf(stderr,
                             "[rpc] call client=0x%08X sid=0x%08X fn=0x%X mode=0x%X send=0x%08X/%u recv=0x%08X/%u t3=0x%08X\n",
                             client, sid, function, GPR_U32(ctx, 6), sendBuffer, sendSize, receiveBuffer,
                             receiveSize, GPR_U32(ctx, 11));
            }
        }

        // The loadfile service is the one that actually reads from the disc: the game sends a module path in
        // the send buffer and expects a module id back. No native IOP server answers sid 0x80000006, so the
        // runtime's own module loader serves it - the same one sceSifLoadModule reaches when a title imports
        // libsif instead of carrying it.
        if (sid == kLoadFileSid)
        {            uint32_t status = 0u;
            uint32_t moduleId = 0u;
            if (function == kLoadFileInitFunction)
            {
                // The game compares this reply against "3000" and "...." and only proceeds when it matches
                // one, i.e. it wants the version of the IOP image it just loaded (IOPRP300 -> "3000").
                status = kLoadFileVersion3000;
            }
            else if (sendBuffer != 0u && sendSize != 0u)
            {
                // The loadfile request is { argLen, 0, path[0xFC], args[] }: the path sits at +8, not at
                // the start of the send buffer (the game copies it to 0x3E2208 and sends from 0x3E2200),
                // and the module arguments follow the path. Dropping them loads modules unconfigured.
                const uint32_t pathAddress = sendBuffer + kLoadFilePathOffset;
                const uint32_t argLength = runtime->Load32(rdram, ctx, sendBuffer);
                const uint32_t argsAddress = sendBuffer + kLoadFileArgsOffset;
                const int32_t loaded =
                    loadModuleFromGuestMemory(rdram, ctx, runtime, pathAddress, argLength, argsAddress);
                if (loaded > 0)
                {
                    moduleId = static_cast<uint32_t>(loaded);
                }
                else
                {
                    status = 0xFFFEFFFFu;
                }
                if (traceRpcEnabled())
                {
                    static uint32_t sPathLogs = 0u;
                    if (sPathLogs < 20u)
                    {
                        ++sPathLogs;
                        std::fprintf(stderr, "[rpc] loadfile path '%.96s'\n",
                                     reinterpret_cast<const char *>(rdram) + (pathAddress & 0x01FFFFFFu));
                    }
                }
            }
            if (receiveBuffer != 0u && receiveSize >= 4u)
            {
                runtime->Store32(rdram, ctx, receiveBuffer, status);
            }
            if (receiveBuffer != 0u && receiveSize >= 8u)
            {
                runtime->Store32(rdram, ctx, receiveBuffer + 4u, moduleId);
            }
            if (traceRpcEnabled())
            {
                std::fprintf(stderr, "[rpc] loadfile fn=0x%X -> status=0x%08X module=%u\n", function, status,
                             moduleId);
            }
            SET_GPR_S32(ctx, 2, 0);
            return;
        }

        // The game's own file server: fn 0 opens a path and answers with the handle. This is the call
        // behind "DVCI: Can't read filelist file.(\AFS\FLIST.DIR)" - the path was never the problem.
        if (sid == kGameFileSid)        {
            if (function == kGameFileOpenFunction)
            {
                const uint32_t handle =
                    (sendBuffer != 0u) ? openGameFile(rdram, ctx, runtime, sendBuffer + kGameFilePathOffset) : 0u;
                if (traceRpcEnabled())
                {
                    static uint32_t sOpenLogs = 0u;
                    if (sOpenLogs < 64u)
                    {
                        ++sOpenLogs;
                        std::fprintf(stderr, "[rpc] gamefile open '%.96s' -> handle %u\n",
                                     reinterpret_cast<const char *>(rdram) +
                                         ((sendBuffer + kGameFilePathOffset) & 0x01FFFFFFu),
                                     handle);
                    }
                }
                if (handle != 0u)
                {
                    // The IOP writes the handle into the request's first word and answers 1 for success -
                    // the caller tests the reply against exactly 1 (FUN_001ae288), which is why the first
                    // file opened "by accident" when its handle happened to be 1.
                    //
                    // The response is a {handle, size} pair: FUN_00101a60 copies response+0x00..0x07 into
                    // the caller's first 8-byte word, and the CRI file device open (0x1AD5A0) reads
                    // `s0+0x24` - i.e. response+0x04 - as the file size in BYTES and stores
                    // `(size + 0x7FF) >> 11` as the handle's sector count. Leaving it zero is what made
                    // every AFS read see "0 sectors remaining" (session 65's seek(END) shim).
                    // dvCiGetFile (FUN_001ae288) likewise returns {handle, size} to its caller.
                    runtime->Store32(rdram, ctx, sendBuffer, handle);
                    const int sizeSlot = gameFileSlot(handle);
                    if (sizeSlot >= 0)
                    {
                        runtime->Store32(rdram, ctx, sendBuffer + 4u,
                                         static_cast<uint32_t>(gGameFileSize[sizeSlot]));
                    }
                    if (receiveBuffer != 0u && receiveSize >= 4u)
                    {
                        runtime->Store32(rdram, ctx, receiveBuffer, 1u);
                    }
                    SET_GPR_S32(ctx, 2, 0);
                    return;
                }
            }
            // Anything else is an unsupported function of this service.
            if (receiveBuffer != 0u && receiveSize >= 4u)
            {
                runtime->Store32(rdram, ctx, receiveBuffer, 0u);
            }
            SET_GPR_S32(ctx, 2, -1);
            return;
        }

        // The game's file data service: state query and reads.
        if (sid == kGameDataSid)        {
            if (function == kGameDataStateFunction)
            {
                if (receiveBuffer != 0u && receiveSize >= 4u)
                {
                    runtime->Store32(rdram, ctx, receiveBuffer, 0u);
                }
                clearGuestRpcBusy(rdram, ctx, runtime, client);
                SET_GPR_S32(ctx, 2, 0);
                return;
            }
            if (function == kGameDataReadFunction && gameFileRead(rdram, ctx, runtime, sendBuffer))
            {
                clearGuestRpcBusy(rdram, ctx, runtime, client);
                SET_GPR_S32(ctx, 2, 0);
                return;
            }
            // Unsupported: leave the caller's state consistent rather than half-done.
            completeGameIo(runtime, rdram, ctx, 0u, 0u);
            SET_GPR_S32(ctx, 2, -1);
            return;
        }

        // IxAudio: answer the DTX/PS2RNA lifecycle so the game's SJX_Init and CRI PS2RNA creation complete.
        if (sid == kIxAudioSid)
        {
            uint32_t reply = 0u;
            for (const uint32_t handleFunction : kIxAudioHandleFunctions)
            {
                if (function == handleFunction)
                {
                    reply = gIxAudioNextHandle++;
                }
            }
            if (receiveBuffer != 0u && receiveSize >= 4u)
            {
                runtime->Store32(rdram, ctx, receiveBuffer, reply);
            }
            if (traceRpcEnabled())
            {
                static uint32_t sLogs = 0u;
                if (sLogs < 32u)
                {
                    ++sLogs;
                    std::fprintf(stderr, "[rpc] ixaudio fn=0x%X -> reply=0x%08X\n", function, reply);
                }
            }
            if (std::getenv("TOL_TRACE_IXAUDIO") != nullptr)
            {
                static uint32_t sDetail = 0u;
                if (sDetail < 40u)
                {
                    ++sDetail;
                    std::string sent;
                    for (uint32_t index = 0u; index < sendSize && index < 32u; index += 4u)
                    {
                        char word[16];
                        std::snprintf(word, sizeof(word), " %08X",
                                      runtime->Load32(rdram, ctx, sendBuffer + index));
                        sent += word;
                    }
                    std::fprintf(stderr,
                                 "[ixaudio] fn=0x%X send=0x%08X/%u [%s ] reply=0x%08X pc=0x%08X ra=0x%08X\n",
                                 function, sendBuffer, sendSize, sent.c_str(), reply, ctx->pc,
                                 GPR_U32(ctx, 31));
                }
            }
            SET_GPR_S32(ctx, 2, 0);
            return;
        }


        // ioman: answer the init so sceSifInitIoman succeeds. Other ioman functions (open/read/...) report
        // "unsupported" rather than pretending, because the game's own file server (sid 0x80000597) is what
        // its DVCI layer actually reads through.
        if (sid == kIomanSid)
        {
            if (function == kIomanInitFunction)
            {
                // The reply's first word is the ioman version, and the game gates every file call on it:
                // FUN_00119770() memcmps it against "3000" and "...." and only lets a call through when it
                // matches one. Answering 0 made every open return -0x10004 and the loading sequence hang.
                if (receiveBuffer != 0u && receiveSize >= 4u)
                {
                    runtime->Store32(rdram, ctx, receiveBuffer, kIomanVersion3000);
                }
                if (receiveBuffer != 0u && receiveSize >= 8u)
                {
                    // Second word 2 would enable the slot-indexed completion path; keep the simpler one.
                    runtime->Store32(rdram, ctx, receiveBuffer + 4u, 0u);
                }
                if (traceRpcEnabled())
                {
                    std::fprintf(stderr, "[rpc] ioman init -> ok\n");
                }
                // The IOP's file layer signals readiness with command 0x80000013, whose handler calls the
                // callback the game registered (FUN_00119520 -> (*(code*)arg[0])(arg[1])). Deliver it so the
                // game's own notification path runs at least once.
                const bool delivered = deliverSifCommand(rdram, ctx, runtime, 0x80000013u, nullptr, 0u);
                if (traceRpcEnabled())
                {
                    std::fprintf(stderr, "[rpc] ioman ready notification -> %s\n",
                                 delivered ? "delivered" : "no SIF layer");
                }
                SET_GPR_S32(ctx, 2, 0);
                return;
            }
            if (traceRpcEnabled())
            {
                static uint32_t sLogs = 0u;
                if (sLogs < 32u)
                {
                    ++sLogs;
                    std::fprintf(stderr, "[rpc] ioman fn=0x%X -> unsupported\n", function);
                }
            }
            // The game's file wrappers are asynchronous: do the work here and signal their semaphore.
            if (handleIomanFileCall(rdram, ctx, runtime, function, sendBuffer, receiveBuffer, receiveSize))
            {
                SET_GPR_S32(ctx, 2, 0);
                return;
            }
            SET_GPR_S32(ctx, 2, -1);
            return;
        }

        // Pad / memory-card service (sid 0x80000593). This used to be answered natively because the IOPRP
        // modules were not relocation-loaded and cdvdfsv never registered a server. With the IOPRP slice now
        // carrying the relocation tables, cdvdfsv serves the sid itself (it is the game's cdvd/pad service),
        // and the cdvdman imports behind it are the LLE kernel's image-backed handlers. Do not intercept it:
        // a native reply here bypasses the real read path.

        ps2_syscalls::SifCallRpc(rdram, ctx, runtime);
    }

    // The PS2 ABI passes the eighth argument of sceSifCallRpc ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¾Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¾ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¾Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¦ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¾Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â¦ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â the SIF RPC end
    // function ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¾Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¾ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¾Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¦ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¾Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â¦ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â in $t3, with the end parameter as the first stack word. This
    // replacement answers the RPC inline (gameFileRead, loadfile, IxAudio, ...),
    // so the normal libsif reply path never runs and that end function would be
    // dropped. Completion-driven callers depend on it: libcdvd's async read
    // (FUN_001029A8 passes 0x1016D0) clears DAT_00385234 from its end function,
    // and without it the CRI read state machine waits forever, freezing the
    // scene/ADXF stream. Run the end function after the body on the scheduler,
    // exactly like the runtime's own SifCallRpc does for the reply callback.
    void tolSifCallRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t endFunction = GPR_U32(ctx, 11);
        const uint32_t sp = GPR_U32(ctx, 29);
        uint32_t endParameter = 0u;
        if (sp + 4u <= PS2_RAM_SIZE)
            endParameter = runtime->Load32(rdram, ctx, sp);

        // Session 152: the end function is documented as arriving in $t3, but the CRI middleware submits
        // (FUN_001260d0 and friends) pass nine arguments per the standard ABI, where $a0-$a3 hold the first
        // four and the rest sit at sp+0x00..sp+0x10. Log every candidate so the real slot is measured, not
        // assumed: a dropped end function is a permanently unsignalled semaphore (the poll at 0x126248).
        if (traceRpcEnabled() && endFunction != 0u)
        {
            static uint32_t sEndLogs = 0u;
            if (sEndLogs < 24u)
            {
                ++sEndLogs;
                const uint32_t s0 = (sp + 0x14u <= PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, sp) : 0u;
                const uint32_t sC = (sp + 0x14u <= PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, sp + 0x0cu) : 0u;
                const uint32_t s10 = (sp + 0x14u <= PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, sp + 0x10u) : 0u;
                std::fprintf(stderr,
                             "[rpc] endfn t3=0x%08X sp0=0x%08X spC=0x%08X sp10=0x%08X a0=0x%08X fn=0x%X mapped=%d\n",
                             endFunction, s0, sC, s10, GPR_U32(ctx, 4), GPR_U32(ctx, 5),
                             runtime->hasFunction(endFunction) ? 1 : 0);
            }
        }

        tolSifCallRpcBody(rdram, ctx, runtime);

        if (endFunction == 0u || !runtime->hasFunction(endFunction))
            return;

        GuestInvocation callback{};
        callback.kind = GuestInvocationKind::RpcCallback;
        callback.context = *ctx;
        callback.context.pc = endFunction;
        SET_GPR_U32(&callback.context, 4, endParameter);
        SET_GPR_U32(&callback.context, 29, runtime->eeScheduler().invocationStackTop());
        SET_GPR_U32(&callback.context, 31, 0u);
        runtime->eeScheduler().queueInvocation(std::move(callback));

        // The libcdvd async read (client 0x3863D0) keeps DAT_00385234 ("read
        // pending") set until its completion runs. FUN_001014C0 only clears it
        // when the reply status is 0xB or the libsif mode flags allow it; the
        // HLE path bypasses the guest SIF reply handler that normally writes
        // those, so the flag can stay set and FUN_00101F70(1) keeps reporting
        // busy, freezing the CRI/ADXF read. This end function is the libcdvd
        // read completion, so the read is done: clear the flag here.
        if (endFunction == 0x001016D0u)
            runtime->Store32(rdram, ctx, 0x00385234u, 0u);
    }

    void installSifRpcOverrides(PS2Runtime &runtime)
    {
        struct Override
        {
            uint32_t pc;
            const char *name;
            PS2Runtime::RecompiledFunction replacement;
        };
        const Override overrides[] = {
            {kGuestSifBindRpc, "sceSifBindRpc", &tolSifBindRpc},
            {kGuestSifCallRpc, "sceSifCallRpc", &tolSifCallRpc},
        };
        for (const Override &entry : overrides)
        {
            if (runtime.lookupFunction(entry.pc) == nullptr)
            {
                std::fprintf(stderr, "[rpc] %s (0x%08X) is not in the function table\n", entry.name, entry.pc);
                continue;
            }
            runtime.replaceFunction(entry.pc, entry.replacement);
        }
        std::fprintf(stderr, "[rpc] native SIF bind/call installed (0x%08X, 0x%08X)\n", kGuestSifBindRpc,
                     kGuestSifCallRpc);
    }

    // ---------------------------------------------------------------------------------------------------------
    // GENERIC PC PROBE (TOL_TRACE_PC=0xADDR[,0xADDR...])
    //
    // Wraps each listed guest function: prints pc/ra/sp on entry and on the return to the runtime. A generated
    // function returns when it hands control back (a jump, a preempting checkpoint, or jr $ra), so the exit line
    // shows where control actually went - which is how a lost return address becomes visible.
    constexpr int kMaxPcProbes = 16;
    uint32_t gPcProbeAddr[kMaxPcProbes] = {};
    PS2Runtime::RecompiledFunction gPcProbeOriginal[kMaxPcProbes] = {};
    int gPcProbeCount = 0;

    int pcProbeIndex(uint32_t pc)
    {
        for (int i = 0; i < gPcProbeCount; ++i)
        {
            if (gPcProbeAddr[i] == pc)
                return i;
        }
        return -1;
    }

    void pcProbeCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int idx = pcProbeIndex(ctx->pc);
        if (idx < 0 || gPcProbeOriginal[idx] == nullptr)
        {
            std::fprintf(stderr, "[pc] probe dispatch with unknown pc=0x%08X\n", ctx->pc);
            return;
        }
        // Count calls and report the argument registers: for a routine like memset(0x109108) that is what says
        // whether the guest is clearing a sane buffer, and the exit line says whether it came back at all.
        static uint32_t sCalls[kMaxPcProbes] = {};
        const uint32_t call = ++sCalls[idx];
        const bool log = call <= 40u || (call % 500u) == 0u;

        if (log)
        {
            std::fprintf(stderr,
                         "[pc] enter 0x%08X #%u a0=0x%08X a1=0x%08X a2=0x%08X a3=0x%08X ra=0x%08X sp=0x%08X\n",
                         gPcProbeAddr[idx], call, GPR_U32(ctx, 4), GPR_U32(ctx, 5), GPR_U32(ctx, 6),
                         GPR_U32(ctx, 7), GPR_U32(ctx, 31), GPR_U32(ctx, 29));
            // TOL_TRACE_PRIM=1: the GS context lives in the scratchpad (measured: a0=0x70000000), so the words
            // that decide texturing can be read directly. +0x12FC is the PRIM register (bit 4 = TME), +0x12E8 is
            // the texture-descriptor sentinel that selects the "direct handle" branch in FUN_001593a0.
            if (std::getenv("TOL_TRACE_PRIM") != nullptr)
            {
                const uint32_t primA0 = GPR_U32(ctx, 4);
                const uint8_t *const sp = ps2GetScratchpadHostPtr();
                if (sp != nullptr && primA0 >= 0x70000000u && primA0 < 0x70004000u)
                {
                    const uint32_t base = primA0 & 0x3FFFu;
                    uint32_t prim = 0u, tex = 0u, texPtr = 0u;
                    std::memcpy(&prim, sp + ((base + 0x12FCu) & 0x3FFFu), 4);
                    std::memcpy(&tex, sp + ((base + 0x12E8u) & 0x3FFFu), 4);
                    std::memcpy(&texPtr, sp + ((base + 0x12E0u) & 0x3FFFu), 4);
                    std::fprintf(stderr,
                                 "[prim] 0x%08X #%u prim=0x%08X tme=%u abe=%u type=%u | tex+12e0=0x%08X "
                                 "+12e8=0x%08X\n",
                                 gPcProbeAddr[idx], call, prim, (prim >> 4) & 1u, (prim >> 6) & 1u, prim & 7u,
                                 texPtr, tex);
                    // The sentinel branch of FUN_001593A0 reads three TEX0 words from *(texPtr+0/+4/+8) and emits
                    // all three; printing them names the descriptor the sprite actually carries.
                    if ((tex & 0xFFFFu) == 0xFFFFu && texPtr != 0u && texPtr + 16u <= PS2_RAM_SIZE)
                    {
                        std::fprintf(stderr,
                                     "[texdesc] texPtr=0x%08X +0=%08X +4=%08X +8=%08X | "
                                     "+4 -> tbp0=%u tbw=%u psm=%u tw=%u th=%u cbp=%u\n",
                                     texPtr, runtime->Load32(rdram, ctx, texPtr + 0u),
                                     runtime->Load32(rdram, ctx, texPtr + 4u),
                                     runtime->Load32(rdram, ctx, texPtr + 8u),
                                     runtime->Load32(rdram, ctx, texPtr + 4u) & 0x3FFFu,
                                     (runtime->Load32(rdram, ctx, texPtr + 4u) >> 14) & 0x3Fu,
                                     (runtime->Load32(rdram, ctx, texPtr + 4u) >> 20) & 0x3Fu,
                                     (runtime->Load32(rdram, ctx, texPtr + 4u) >> 26) & 0xFu,
                                     (runtime->Load32(rdram, ctx, texPtr + 4u) >> 30) & 0xFu,
                                     (runtime->Load32(rdram, ctx, texPtr + 4u) >> 5) & 0x3FFFu);
                    }
                }
            }
        }
        // TOL_DUMP_A0=<pc>:<len>          dump len bytes at a0 when the probed pc enters (RDRAM only)
        // TOL_DUMP_MEM=<addr>:<len>@<pc>  dump a fixed RDRAM range when the probed pc enters
        // Diagnostics for request-struct / packet-buffer comparisons against the reference.
        const auto dumpRange = [&](const char *label, uint32_t address, uint32_t len) {
            const uint32_t base = address & 0x1FFFFFFFu;
            if (base + len > PS2_RAM_SIZE)
            {
                std::fprintf(stderr, "[dump] %s 0x%08X len=%u is outside RDRAM\n", label, address, len);
                return;
            }
            std::fprintf(stderr, "[dump] %s @0x%08X len=%u\n", label, base, len);
            for (uint32_t offset = 0; offset < len; offset += 16u)
            {
                std::fprintf(stderr, "  +%03X", offset);
                for (uint32_t k = 0; k < 16u && offset + k < len; k += 4u)
                {
                    uint32_t word = 0u;
                    std::memcpy(&word, rdram + base + offset + k, 4u);
                    std::fprintf(stderr, " %08X", word);
                }
                std::fprintf(stderr, "\n");
            }
        };
        // TOL_DUMP_SPR=<addr>:<len>@<pc>  scratchpad dump (0x70000000..0x70004000); the sprite vertex block
        // the card packet is copied from lives at scratchpad+0x1260.
        if (const char *dumpSpr = std::getenv("TOL_DUMP_SPR"))
        {
            const char *at = std::strchr(dumpSpr, '@');
            const unsigned long dumpPc = at != nullptr ? std::strtoul(at + 1, nullptr, 0) : 0ul;
            if (at != nullptr && gPcProbeAddr[idx] == dumpPc && call <= 400u)
            {
                const unsigned long address = std::strtoul(dumpSpr, nullptr, 0);
                const char *colon = std::strchr(dumpSpr, ':');
                const uint32_t len =
                    colon != nullptr ? static_cast<uint32_t>(std::strtoul(colon + 1, nullptr, 0)) : 0x90u;
                const uint8_t *spr = ps2GetScratchpadHostPtr();
                if (spr != nullptr && address >= 0x70000000u && address < 0x70004000u)
                {
                    const uint32_t base = address & 0x3FFFu;
                    std::fprintf(stderr, "[spr] call=%u @0x%08X len=%u\n", call, address, len);
                    for (uint32_t offset = 0; offset < len; offset += 16u)
                    {
                        std::fprintf(stderr, "  +%03X", offset);
                        for (uint32_t k = 0; k < 16u && offset + k < len; k += 4u)
                        {
                            uint32_t word = 0u;
                            std::memcpy(&word, spr + ((base + offset + k) & 0x3FFFu), 4u);
                            std::fprintf(stderr, " %08X", word);
                        }
                        std::fprintf(stderr, "\n");
                    }
                }
            }
        }
        if (const char *dumpA0 = std::getenv("TOL_DUMP_A0"))
        {
            const unsigned long dumpPc = std::strtoul(dumpA0, nullptr, 0);
            const char *colon = std::strchr(dumpA0, ':');
            const uint32_t len = colon != nullptr ? static_cast<uint32_t>(std::strtoul(colon + 1, nullptr, 0)) : 0x100u;
            if (gPcProbeAddr[idx] == dumpPc)
                dumpRange("a0", GPR_U32(ctx, 4), len);
        }
        if (const char *dumpMem = std::getenv("TOL_DUMP_MEM"))
        {
            const char *at = std::strchr(dumpMem, '@');
            const unsigned long dumpPc = at != nullptr ? std::strtoul(at + 1, nullptr, 0) : 0ul;
            if (at != nullptr && gPcProbeAddr[idx] == dumpPc)
            {
                const unsigned long address = std::strtoul(dumpMem, nullptr, 0);
                const char *colon = std::strchr(dumpMem, ':');
                const uint32_t len =
                    colon != nullptr ? static_cast<uint32_t>(std::strtoul(colon + 1, nullptr, 0)) : 0x100u;
                dumpRange("mem", static_cast<uint32_t>(address), len);
            }
        }
        gPcProbeOriginal[idx](rdram, ctx, runtime);
        if (log)
        {
            std::fprintf(stderr, "[pc] exit  0x%08X #%u pc=0x%08X ra=0x%08X v0=0x%08X\n", gPcProbeAddr[idx], call,
                         ctx->pc, GPR_U32(ctx, 31), GPR_U32(ctx, 2));
        }
    }

    void installPcProbes(PS2Runtime &runtime)
    {
        const char *spec = std::getenv("TOL_TRACE_PC");
        if (spec == nullptr || *spec == '\0')
            return;

        const char *cursor = spec;
        while (*cursor != '\0' && gPcProbeCount < kMaxPcProbes)
        {
            char *end = nullptr;
            const unsigned long value = std::strtoul(cursor, &end, 0);
            if (end == cursor)
                break;
            const uint32_t pc = static_cast<uint32_t>(value);
            PS2Runtime::RecompiledFunction original = runtime.lookupFunction(pc);
            if (original == nullptr)
            {
                std::fprintf(stderr, "[pc] 0x%08X is not in the function table\n", pc);
            }
            else
            {
                gPcProbeAddr[gPcProbeCount] = pc;
                gPcProbeOriginal[gPcProbeCount] = original;
                ++gPcProbeCount;
                runtime.replaceFunction(pc, &pcProbeCall);
                std::fprintf(stderr, "[pc] probe installed on 0x%08X\n", pc);
            }
            cursor = (*end == ',') ? end + 1 : end;
            while (*cursor == ' ')
                ++cursor;
        }
    }

    bool traceSifEnabled()
    {
        static const bool enabled = std::getenv("TOL_TRACE_SIF") != nullptr;
        return enabled;
    }

    // SIF register block as used by this title's own driver (all physical addresses; the guest reaches them
    // uncached through 0xB000xxxx, which the runtime translates).
    constexpr uint32_t kSifMscom = 0x10001000u; // EE -> IOP command / status
    constexpr uint32_t kSifSmcom = 0x10001010u; // IOP -> EE command / status
    constexpr uint32_t kIopPendingBit = 0x800u;

    // ---------------------------------------------------------------------------------------------------------
    // TICK LOOP PROBE (TOL_TRACE_TICK=1)
    //
    // FUN_0011F650 is the timer-tick dispatcher the guest parks in after SetupThread/SetupHeap. Its state block is
    // addressed as `s5 - 0x7308` with `s5 = 0x00390000` (emitted verbatim as `lui $s5, 0x39` at 0x11F690), so
    // state = 0x00388CF8 and the active list head is the 32-bit pointer at state + 0x18 = 0x00388D10. That is read
    // from the recompiled code, not guessed.
    //
    // Layout of the state block, from FUN_0011F650 / FUN_0011F590 / FUN_0011F618:
    //   +0x00 u32  timer-2 overflow counter (the high half of the 64-bit time base)
    //   +0x10 u32  node count
    //   +0x14 u32  free-list head
    //   +0x18 u32  active-list head      <- the queue the tick drains
    //   +0x1C u32  handle currently running
    //
    // Layout of one node (32-bit pointer, fields per the same three functions):
    //   +0x00 u32 next | +0x08 u32 id | +0x0C u32 flags (bit 1 = periodic)
    //   +0x10 u64 interval | +0x18 u64 last | +0x20 u64 start | +0x28 u32 callback | +0x30 u32 arg
    constexpr uint32_t kTickLoopPc = 0x0011F650u;
    constexpr uint32_t kTickState = 0x00388CF8u;
    constexpr uint32_t kTickOffCount = 0x10u;
    constexpr uint32_t kTickOffFree = 0x14u;
    constexpr uint32_t kTickOffActive = 0x18u;
    constexpr uint32_t kTickOffCurrent = 0x1Cu;

    PS2Runtime::RecompiledFunction gTickOriginal = nullptr;
    uint32_t gTickEntries = 0u;

    bool tickTraceEnabled()
    {
        static const bool enabled = std::getenv("TOL_TRACE_TICK") != nullptr;
        return enabled;
    }

    bool plausibleNode(uint32_t pc)
    {
        return (pc & 3u) == 0u && pc >= 0x00100000u && pc < 0x02000000u;
    }

    void dumpTickQueue(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t entries)
    {
        // $s5 is 0 on entry: the function loads it itself (`lui $s5, 0x39` at 0x11F690), so the state block has to
        // come from the recompiled code rather than from the entry register file. Measured, not assumed.
        const uint32_t s5 = GPR_U32(ctx, 21);
        const uint32_t state = kTickState;
        const uint32_t count = runtime->Load32(rdram, ctx, state + kTickOffCount);
        const uint32_t freeHead = runtime->Load32(rdram, ctx, state + kTickOffFree);
        const uint32_t active = runtime->Load32(rdram, ctx, state + kTickOffActive);
        const uint32_t current = runtime->Load32(rdram, ctx, state + kTickOffCurrent);

        std::fprintf(stderr,
                     "[tick] #%u s5=0x%08X sp=0x%08X ra=0x%08X state=0x%08X count=%u free=0x%08X active=0x%08X "
                     "current=0x%08X\n",
                     entries, s5, GPR_U32(ctx, 29), GPR_U32(ctx, 31), state, count, freeHead, active, current);

        uint32_t node = active;
        for (int i = 0; i < 8 && plausibleNode(node); ++i)
        {
            const uint32_t next = runtime->Load32(rdram, ctx, node + 0x00u);
            const uint32_t id = runtime->Load32(rdram, ctx, node + 0x08u);
            const uint32_t flags = runtime->Load32(rdram, ctx, node + 0x0Cu);
            const uint32_t interval = runtime->Load32(rdram, ctx, node + 0x10u);
            const uint32_t last = runtime->Load32(rdram, ctx, node + 0x18u);
            const uint32_t start = runtime->Load32(rdram, ctx, node + 0x20u);
            const uint32_t callback = runtime->Load32(rdram, ctx, node + 0x28u);
            const uint32_t arg = runtime->Load32(rdram, ctx, node + 0x30u);
            std::fprintf(stderr,
                         "[tick]   node[%d] @0x%08X next=0x%08X id=0x%08X flags=0x%08X interval=%u last=%u "
                         "start=%u cb=0x%08X arg=0x%08X\n",
                         i, node, next, id, flags, interval, last, start, callback, arg);
            if (next == node)
                break;
            node = next;
        }
        if (!plausibleNode(active))
            std::fprintf(stderr, "[tick]   active list EMPTY\n");
    }

    void tickProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t entry = ++gTickEntries;
        // The loop runs ~16x/s; log the first few passes and then a heartbeat, so a 15 s run stays readable.
        if (entry <= 6u || (entry % 64u) == 0u)
            dumpTickQueue(rdram, ctx, runtime, entry);

        if (gTickOriginal != nullptr)
            gTickOriginal(rdram, ctx, runtime);
    }

    // Native implementation of the guest's SIF command issuer - FUN_0011F400 at 0x0011F400.
    //
    // Contract, pinned from all three call sites (0x11F338, 0x11F854, 0x11FC74):
    //   - the return value is never consumed (two callers set v0 themselves right after the call);
    //   - the effect is the register write; completion is observed by the caller polling 0x10001010 for bit
    //     0x800, clearing it and bumping a retry counter when it is set, against a 0x7333 timeout.
    //
    // On hardware the IOP clears that bit once it has taken the command. This runtime has no IOP behind the
    // register file, so the bit stays exactly as the guest wrote it (0x0F82 / 0x0B82 both carry 0x800), the
    // caller sees "still pending" on every pass and retries forever - which is the boot stall: no file I/O, no
    // draws. The native equivalent of an IOP that accepts immediately is to complete the command here.
    [[maybe_unused]] void tolSifIssueCommand(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t command = GPR_U32(ctx, 4);

        const uint32_t mscom = runtime->Load32(rdram, ctx, kSifMscom);
        const uint32_t smcom = runtime->Load32(rdram, ctx, kSifSmcom);
        runtime->Store32(rdram, ctx, kSifMscom, mscom & ~kIopPendingBit);
        runtime->Store32(rdram, ctx, kSifSmcom, smcom & ~kIopPendingBit);

        if (traceSifEnabled())
        {
            static uint32_t sIssued = 0u;
            if (sIssued < 64u)
            {
                ++sIssued;
                std::fprintf(stderr,
                             "[sif-native] command=0x%08x mscom 0x%08x->done smcom 0x%08x->done\n",
                             command, mscom, smcom);
            }
        }

        SET_GPR_U32(ctx, 2, 0u);
    }

    // ---------------------------------------------------------------------------------------------------------
    // DVCI / CRI ASYNC-LOAD PROBE (TOL_TRACE_DVCI=1)
    //
    // The loading sequence FUN_001664d0 starts six AFS loads and then waits on
    //
    //     while (FUN_00196460(i) != 3) FUN_0019a080();     // FUN_0019a080 is the CRI I/O pump
    //
    // so the whole screen advance depends on that poll reaching 3. This probe wraps the poll and dumps the state
    // block it reads. Every address below is taken from the disassembly of FUN_001961a8 (request), FUN_00196460
    // (poll) and FUN_00196f58 (read step), not from guesses:
    //
    //   0x3910A4 u32   progress: entry index inside the current request
    //   0x3910A8 u32   CRI handle record serving the request (a 0x238-byte slot in the table at 0x3A7FB0)
    //   0x3910AC s32   load index i in flight (-1 = idle)
    //   0x3910B0 u32   read buffer, malloc'd by the caller (the AFS path was memcpy'd to +4)
    //   0x3910B4 u32   block count (request size >> 11)
    //   0x390B78 u32[] per-index request records
    //
    // Handle record layout, from FUN_001b1690 / FUN_001b0d00: +0x01 u8 state (2 = read in flight, 3 = done),
    // +0x04 u8 flags, +0x08 u32 entry count, +0x20 u32 queue cursor, +0x24 u32 size, +0x28 u32 byte offset.
    // The addresses were confirmed against the disassembly of FUN_00196460 (`lui v0,0x39; lw v1,0x10ac(v0)`).
    constexpr uint32_t kDvciPollPc = 0x00196460u;
    constexpr uint32_t kDvciProgress = 0x003910A4u;
    constexpr uint32_t kDvciHandlePtr = 0x003910A8u;
    constexpr uint32_t kDvciLoadIndex = 0x003910ACu;
    constexpr uint32_t kDvciBuffer = 0x003910B0u;
    constexpr uint32_t kDvciBlocks = 0x003910B4u;
    constexpr uint32_t kDvciRequestTable = 0x00390B78u;
    constexpr uint32_t kCriHandleTable = 0x003A7FB0u;
    constexpr uint32_t kCriHandleStride = 0x238u;
    constexpr int kCriHandleCount = 32;
    constexpr uint32_t kCriDispatchTable = 0x0049C6A0u;
    constexpr uint32_t kCriDispatchStride = 0x30u;
    constexpr uint32_t kCriRequestPool = 0x003B1998u;
    constexpr uint32_t kCriRequestInUse = 0x003B199Cu;

    PS2Runtime::RecompiledFunction gDvciPollOriginal = nullptr;

    bool dvciTraceEnabled()
    {
        static const bool enabled = std::getenv("TOL_TRACE_DVCI") != nullptr;
        return enabled;
    }

    void dumpDvci(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t call, int32_t result)
    {
        const uint32_t loadIndex = runtime->Load32(rdram, ctx, kDvciLoadIndex);
        const uint32_t progress = runtime->Load32(rdram, ctx, kDvciProgress);
        const uint32_t handle = runtime->Load32(rdram, ctx, kDvciHandlePtr);
        const uint32_t buffer = runtime->Load32(rdram, ctx, kDvciBuffer);
        const uint32_t blocks = runtime->Load32(rdram, ctx, kDvciBlocks);

        std::fprintf(stderr,
                     "[dvci] #%u poll(i=%u) -> %d | pc=0x%08X ra=0x%08X | load=%d progress=%u handle=0x%08X "
                     "buf=0x%08X blocks=%u\n",
                     call, GPR_U32(ctx, 4), result, ctx->pc, GPR_U32(ctx, 31),
                     static_cast<int32_t>(loadIndex), progress, handle, buffer, blocks);

        if (handle >= 0x00100000u && handle < 0x02000000u)
        {
            std::fprintf(stderr, "[dvci]   handle:");
            for (uint32_t off = 0u; off <= 0x2Cu; off += 4u)
                std::fprintf(stderr, " +%02X=%08X", off, runtime->Load32(rdram, ctx, handle + off));
            std::fprintf(stderr, "\n");
            std::fprintf(stderr, "[dvci]   state=%u flags=%u type=%u\n",
                         static_cast<unsigned>(runtime->Load8(rdram, ctx, handle + 1u)),
                         static_cast<unsigned>(runtime->Load8(rdram, ctx, handle + 4u)),
                         static_cast<unsigned>(runtime->Load8(rdram, ctx, handle + 0x0Fu)));
        }

        if (buffer >= 0x00100000u && buffer < 0x02000000u)
        {
            char path[0x40] = {};
            for (uint32_t i = 0u; i < sizeof(path) - 1u; ++i)
            {
                const uint8_t byte = runtime->Load8(rdram, ctx, buffer + 4u + i);
                if (byte == 0u)
                    break;
                path[i] = static_cast<char>(byte);
            }
            std::fprintf(stderr, "[dvci]   request: +00=%08X +04=%08X +08=%08X +0C=%08X +110=%08X +114=%08X path='%s'\n",
                         runtime->Load32(rdram, ctx, buffer + 0x00u),
                         runtime->Load32(rdram, ctx, buffer + 0x04u),
                         runtime->Load32(rdram, ctx, buffer + 0x08u),
                         runtime->Load32(rdram, ctx, buffer + 0x0Cu),
                         runtime->Load32(rdram, ctx, buffer + 0x110u),
                         runtime->Load32(rdram, ctx, buffer + 0x114u), path);
        }

        // The 32 slots of the CRI handle table; only slots that look live are worth printing.
        for (int slot = 0; slot < kCriHandleCount; ++slot)
        {
            const uint32_t record = kCriHandleTable + static_cast<uint32_t>(slot) * kCriHandleStride;
            const uint32_t state = runtime->Load8(rdram, ctx, record + 1u);
            const uint32_t flags = runtime->Load8(rdram, ctx, record + 4u);
            const uint32_t size = runtime->Load32(rdram, ctx, record + 0x24u);
            if (state == 0u && flags == 0u && size == 0u)
                continue;
            std::fprintf(stderr,
                         "[dvci]   slot[%d] state=%u flags=%u entries=%u cursor=%u size=%u\n", slot,
                         static_cast<unsigned>(state), static_cast<unsigned>(flags),
                         runtime->Load32(rdram, ctx, record + 0x08u),
                         runtime->Load32(rdram, ctx, record + 0x20u), size);
        }

        // Raw heads: the device slot table the ADXF pump walks (0x3A7FB0, 0x238 per slot, live when byte 0
        // is 1), the six dispatch callbacks of pump slot 5 (0x49C6A0 + 5*0x30), and the CRI request pool at
        // 0x3B1998 (0x40 per record, in-use flag at 0x3B199C + i*0x10).
        if (call == 1u || call == 20000u)
        {
            for (int slot = 0; slot < 3; ++slot)
            {
                const uint32_t record = kCriHandleTable + static_cast<uint32_t>(slot) * kCriHandleStride;
                std::fprintf(stderr, "[dvci]   za7fb0[%d]:", slot);
                for (uint32_t off = 0u; off <= 0x1Cu; off += 4u)
                    std::fprintf(stderr, " +%02X=%08X", off, runtime->Load32(rdram, ctx, record + off));
                std::fprintf(stderr, "\n");
            }
            std::fprintf(stderr, "[dvci]   pump5 callbacks:");
            for (uint32_t i = 0u; i < 6u; ++i)
                std::fprintf(stderr, " %u=0x%08X", i,
                             runtime->Load32(rdram, ctx, kCriDispatchTable + 5u * kCriDispatchStride + i * 8u));
            std::fprintf(stderr, "\n");
            std::fprintf(stderr, "[dvci]   adxf pump: gate=0x%08X\n", runtime->Load32(rdram, ctx, 0x0039E838u));
            for (int slot = 0; slot < 6; ++slot)
            {
                const uint32_t record =
                    runtime->Load32(rdram, ctx, kDvciRequestTable + static_cast<uint32_t>(slot) * 4u);
                if (record < 0x00100000u || record >= 0x02000000u)
                {
                    std::fprintf(stderr, " [dvci]   reqrec[%d]=0x%08X (not a pointer)\n", slot, record);
                    continue;
                }
                std::fprintf(stderr, " [dvci]   reqrec[%d]=0x%08X:", slot, record);
                for (uint32_t off = 0u; off <= 0x1Cu; off += 4u)
                    std::fprintf(stderr, " +%02X=%08X", off, runtime->Load32(rdram, ctx, record + off));
                std::fprintf(stderr, " type=%u\n", runtime->Load8(rdram, ctx, record + 0x0Fu));
                std::fprintf(stderr, " [dvci]     extents[%d]:", slot);
                for (uint32_t off = 0x100u; off <= 0x128u; off += 4u)
                    std::fprintf(stderr, " +%03X=%08X", off, runtime->Load32(rdram, ctx, record + off));
                std::fprintf(stderr, "\n");
            }
            for (int slot = 0; slot < 4; ++slot)
            {
                const uint32_t record = 0x0039E848u + static_cast<uint32_t>(slot) * 0x60u;
                std::fprintf(stderr, " [dvci]   adxf[%d] active=%u:", slot, runtime->Load8(rdram, ctx, record));
                for (uint32_t off = 0u; off <= 0x1Cu; off += 4u)
                    std::fprintf(stderr, " +%02X=%08X", off, runtime->Load32(rdram, ctx, record + off));
                std::fprintf(stderr, "\n");
            }
            {
                // The reader the DVCI handle points at (handle + 4) is slot 16 of the same table.
                const uint32_t handle = runtime->Load32(rdram, ctx, kDvciHandlePtr);
                const uint32_t reader = handle >= 0x00100000u && handle < 0x02000000u
                                            ? runtime->Load32(rdram, ctx, handle + 4u)
                                            : 0u;
                if (reader >= 0x00100000u && reader < 0x02000000u)
                {
                    std::fprintf(stderr, "[dvci]   reader slot=0x%08X:", reader);
                    for (uint32_t off = 0u; off <= 0x2Cu; off += 4u)
                        std::fprintf(stderr, " +%02X=%08X", off, runtime->Load32(rdram, ctx, reader + off));
                    std::fprintf(stderr, " active=%u\n", runtime->Load8(rdram, ctx, reader));
                    std::fprintf(stderr, "[dvci]   reader tail:");
                    for (uint32_t off = 0x30u; off <= 0x5Cu; off += 4u)
                        std::fprintf(stderr, " +%02X=%08X", off, runtime->Load32(rdram, ctx, reader + off));
                    std::fprintf(stderr, "\n[dvci]   reader flags: 44=%u 45=%u 46=%u 47=%u 48=%u 49=%u\n",
                                 runtime->Load8(rdram, ctx, reader + 0x44u),
                                 runtime->Load8(rdram, ctx, reader + 0x45u),
                                 runtime->Load8(rdram, ctx, reader + 0x46u),
                                 runtime->Load8(rdram, ctx, reader + 0x47u),
                                 runtime->Load8(rdram, ctx, reader + 0x48u),
                                 runtime->Load8(rdram, ctx, reader + 0x49u));
                    // reader+8 is the CRI file object: [0] = device object with inline slots
                    // (+0x10 open, +0x18 seek, +0x1C tell, +0x20 read submit, +0x2C status), [1] = device handle.
                    const uint32_t fileObject = runtime->Load32(rdram, ctx, reader + 8u);
                    if (fileObject >= 0x00100000u && fileObject < 0x02000000u)
                    {
                        const uint32_t device = runtime->Load32(rdram, ctx, fileObject);
                        std::fprintf(stderr, "[dvci]   fileobj=0x%08X dev=0x%08X handle=0x%08X\n", fileObject, device,
                                     runtime->Load32(rdram, ctx, fileObject + 4u));
                        if (device >= 0x00100000u && device < 0x02000000u)
                        {
                            std::fprintf(stderr, "[dvci]     dev slots:");
                            for (uint32_t off = 0u; off <= 0x2Cu; off += 4u)
                                std::fprintf(stderr, " +%02X=%08X", off, runtime->Load32(rdram, ctx, device + off));
                            std::fprintf(stderr, "\n");
                        }
                    }
                }
            }
            for (int slot = 0; slot < 4; ++slot)
            {
                const uint32_t record = kCriRequestPool + static_cast<uint32_t>(slot) * 0x40u;
                std::fprintf(stderr, " [dvci]   req[%d] used=%u:", slot,
                             runtime->Load32(rdram, ctx, kCriRequestInUse + static_cast<uint32_t>(slot) * 0x40u));
                for (uint32_t off = 0u; off <= 0x1Cu; off += 4u)
                    std::fprintf(stderr, " +%02X=%08X", off, runtime->Load32(rdram, ctx, record + off));
                std::fprintf(stderr, "\n");
            }
        }
    }

    // The poll reports failures through FUN_00195A18, which formats the message with the library's own sprintf;
    // wrapping it and dumping its string argument is what names the failing branch instead of guessing from the
    // decompiler's shape.
    constexpr uint32_t kDvciErrorPrintPc = 0x00195A18u;
    PS2Runtime::RecompiledFunction gDvciErrorPrintOriginal = nullptr;

    std::string guestString(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address)
    {
        std::string text;
        if (address < 0x00100000u || address >= 0x02000000u)
            return text;
        for (uint32_t i = 0u; i < 160u; ++i)
        {
            const uint8_t byte = runtime->Load8(rdram, ctx, address + i);
            if (byte == 0u)
                break;
            text.push_back(static_cast<char>(byte < 0x20u || byte > 0x7Eu ? '.' : byte));
        }
        return text;
    }

    void dvciErrorPrintProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sPrints = 0u;
        if (++sPrints <= 24u)
        {
            std::fprintf(stderr, "[dvci] error print ra=0x%08X text='%s'\n", GPR_U32(ctx, 31),
                         guestString(rdram, ctx, runtime, GPR_U32(ctx, 4)).c_str());
        }
        if (gDvciErrorPrintOriginal != nullptr)
            gDvciErrorPrintOriginal(rdram, ctx, runtime);
    }

    constexpr uint32_t kDvciStartPc = 0x00196058u;
    PS2Runtime::RecompiledFunction gDvciStartOriginal = nullptr;

    void dvciStartProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sStarts = 0u;
        const uint32_t call = ++sStarts;
        const uint32_t index = GPR_U32(ctx, 4);

        if (gDvciStartOriginal != nullptr)
            gDvciStartOriginal(rdram, ctx, runtime);

        if (call <= 24u)
        {
            std::fprintf(stderr, "[dvci] start(i=%u) #%u -> %d | ptid=%d handle=0x%08X\n", index, call,
                         static_cast<int32_t>(GPR_U32(ctx, 2)),
                         static_cast<int32_t>(runtime->Load32(rdram, ctx, kDvciLoadIndex)),
                         runtime->Load32(rdram, ctx, kDvciHandlePtr));
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // The CRI file device keeps the file size at device-handle+0x08 and the current position at +0x0C, both
    // counted in 2048-byte SECTORS; its seek slot FUN_001AD780 computes position = [+0x08] + offset for SEEK_END
    // and its tell slot FUN_001AD818 returns [+0x0C]. FUN_0019f298 turns that into the ADXF stream's sector
    // count (stream+0x14) and byte window (stream+0x10 = count << 11), and FUN_00196960 copies it into the DVCI
    // handle's +0x0C.
    //
    // This used to need a shim (TOL_DVCI_SIZE_SHIM) that answered seek(END) from the host file size, because
    // the device never learned the size: the open reply is {base, sizeInBytes} and only the base was filled.
    // The file server now returns the real size at request+0x04 (see openGameFile), so the guest computes the
    // sector count itself and the shim is gone. Do not reintroduce it - if the size reads 0 again, the open
    // reply is the place to look.

    // The ADXF stream step (FUN_0019F298) is what should advance a stream: it opens the file, computes the window
    // and, at its tail, calls the read step FUN_0019EF58 when (`state == 2 && stream[0x49] == 1`). Probing the step
    // itself (rather than the DVCI handle from the main thread) shows the flags at the exact moment the worker pumps.
    constexpr uint32_t kAdxfStepPc = 0x0019F298u;
    PS2Runtime::RecompiledFunction gAdxfStepOriginal = nullptr;
    // Shared counter: the poll freeze is really the question "is anyone still pumping the ADXF streams?", so
    // the poll line reports how many times the stream step has run so far.
    uint32_t gAdxfStepCalls = 0u;
    uint64_t gAdxfStepWallNs = 0u;
    uint64_t gAdxfStepCpuNs = 0u;
    uint64_t threadCpuTimeNs();

    void dumpStream(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t stream, const char *when)
    {
        if (stream < 0x00100000u || stream >= 0x02000000u)
        {
            std::fprintf(stderr, "[adxf] %s stream=0x%08X (not a pointer)\n", when, stream);
            return;
        }
        // stream+0x08 is the file object created by the ADXF open; its second word is the device handle the
        // CRI file driver uses (0x003A6B00 + index*0x48), whose byte +2 is the transfer state (1 = done).
        uint32_t devHandle = 0u;
        const uint32_t fileObject = runtime->Load32(rdram, ctx, stream + 8u);
        if (fileObject >= 0x00100000u && fileObject < 0x02000000u && (fileObject & 3u) == 0u)
        {
            devHandle = runtime->Load32(rdram, ctx, fileObject + 4u);
        }
        std::fprintf(stderr,
                     "[adxf] %s stream=0x%08X state=%u | 44=%u 45=%u 46=%u 47=%u 48=%u 49=%u"
                     " | +10=%08X +14=%08X +18=%08X +1C=%08X +20=%08X +24=%08X +28=%08X"
                     " | +2C=%08X +30=%08X +34=%08X +40=%08X +50=%08X +54=%08X +58=%08X +5C=%08X"
                     " | dev=%08X devState=%u sync=%u\n",
                     when, stream, runtime->Load8(rdram, ctx, stream + 1u),
                     runtime->Load8(rdram, ctx, stream + 0x44u), runtime->Load8(rdram, ctx, stream + 0x45u),
                     runtime->Load8(rdram, ctx, stream + 0x46u), runtime->Load8(rdram, ctx, stream + 0x47u),
                     runtime->Load8(rdram, ctx, stream + 0x48u), runtime->Load8(rdram, ctx, stream + 0x49u),
                     runtime->Load32(rdram, ctx, stream + 0x10u), runtime->Load32(rdram, ctx, stream + 0x14u),
                     runtime->Load32(rdram, ctx, stream + 0x18u), runtime->Load32(rdram, ctx, stream + 0x1Cu),
                     runtime->Load32(rdram, ctx, stream + 0x20u), runtime->Load32(rdram, ctx, stream + 0x24u),
                     runtime->Load32(rdram, ctx, stream + 0x28u), runtime->Load32(rdram, ctx, stream + 0x2Cu),
                     runtime->Load32(rdram, ctx, stream + 0x30u), runtime->Load32(rdram, ctx, stream + 0x34u),
                     runtime->Load32(rdram, ctx, stream + 0x40u),
                     runtime->Load32(rdram, ctx, stream + 0x50u), runtime->Load32(rdram, ctx, stream + 0x54u),
                     runtime->Load32(rdram, ctx, stream + 0x58u), runtime->Load32(rdram, ctx, stream + 0x5Cu),
                     devHandle,
                     (devHandle >= 0x00100000u && devHandle < 0x02000000u)
                         ? runtime->Load8(rdram, ctx, devHandle + 2u)
                         : 0u,
                     runtime->Load32(rdram, ctx, 0x003A7784u));
        std::fprintf(stderr,
                     "[adxf]   +04=%08X +08=%08X +0C=%08X +3C=%08X +60=%08X devActive=%u pumpGuard=%u\n",
                     runtime->Load32(rdram, ctx, stream + 4u),
                     runtime->Load32(rdram, ctx, stream + 8u),
                     runtime->Load32(rdram, ctx, stream + 0xCu),
                     runtime->Load32(rdram, ctx, stream + 0x3Cu),
                     runtime->Load32(rdram, ctx, stream + 0x60u),
                     static_cast<unsigned>(runtime->Load8(rdram, ctx, 0x003A55D0u)),
                     static_cast<unsigned>(runtime->Load32(rdram, ctx, 0x00393208u)));
        const uint32_t pathPtr = runtime->Load32(rdram, ctx, stream + 0x50u);
        if (pathPtr >= 0x00100000u && pathPtr < 0x02000000u)
        {
            char path[64] = {};
            for (int i = 0; i < 63; ++i)
            {
                path[i] = static_cast<char>(runtime->Load8(rdram, ctx, pathPtr + static_cast<uint32_t>(i)));
                if (path[i] == '\0')
                    break;
            }
            std::fprintf(stderr, "[adxf]   path=0x%08X '%s'\n", pathPtr, path);
        }
    }

    void adxfStepProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        static uint32_t sSame = 0u;
        static uint32_t sLastTuple = 0xFFFFFFFFu;
        const uint32_t call = ++sCalls;
        const uint32_t stream = GPR_U32(ctx, 4);
        const bool log = call <= 40u;
        ++gAdxfStepCalls;

        if (log)
            dumpStream(rdram, ctx, runtime, stream, "step-in ");

        if (gAdxfStepOriginal != nullptr)
        {
            const auto wall0 = std::chrono::steady_clock::now();
            const uint64_t cpu0 = threadCpuTimeNs();
            gAdxfStepOriginal(rdram, ctx, runtime);
            const uint64_t cpu1 = threadCpuTimeNs();
            const auto wall1 = std::chrono::steady_clock::now();
            gAdxfStepWallNs += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(wall1 - wall0).count());
            gAdxfStepCpuNs += cpu1 - cpu0;
            if ((gAdxfStepCalls % 100u) == 0u)
            {
                const double wallMs = static_cast<double>(gAdxfStepWallNs) / 1.0e6;
                const double cpuMs = static_cast<double>(gAdxfStepCpuNs) / 1.0e6;
                const double ratio = gAdxfStepWallNs != 0u
                                         ? static_cast<double>(gAdxfStepCpuNs) / static_cast<double>(gAdxfStepWallNs)
                                         : 0.0;
                const double stepsPerRead =
                    gGameFileReadCount != 0u
                        ? static_cast<double>(gAdxfStepCalls) / static_cast<double>(gGameFileReadCount)
                        : 0.0;
                std::fprintf(stderr,
                             "[adxf-time] steps=%u wall=%.1fms cpu=%.1fms cpu/wall=%.3f reads=%u steps/read=%.2f\n",
                             gAdxfStepCalls, wallMs, cpuMs, ratio, gGameFileReadCount, stepsPerRead);
            }
        }

        // Stall detector: the stream step FUN_0019F298 is a no-op unless it decides to call the read/completion
        // state machine FUN_0019EF58, and the whole DVCI load waits on that. When it stops changing anything the
        // poll can never see handle state 3, so print the fields the decision uses instead of guessing.
        if (stream >= 0x00100000u && stream < 0x02000000u && (stream & 3u) == 0u)
        {
            const uint32_t state = runtime->Load8(rdram, ctx, stream + 1u);
            const uint32_t busy = runtime->Load8(rdram, ctx, stream + 2u);
            const uint32_t f45 = runtime->Load8(rdram, ctx, stream + 0x45u);
            const uint32_t f48 = runtime->Load8(rdram, ctx, stream + 0x48u);
            const uint32_t f49 = runtime->Load8(rdram, ctx, stream + 0x49u);
            const uint32_t buf = runtime->Load32(rdram, ctx, stream + 0x24u);
            const uint32_t doneBytes = runtime->Load32(rdram, ctx, stream + 0x34u);
            const uint32_t blocks = runtime->Load32(rdram, ctx, stream + 0x58u);
            const uint32_t window = runtime->Load32(rdram, ctx, stream + 0x5Cu);
            uint32_t devState = 0u;
            uint32_t devBase = 0u;
            const uint32_t fileObject = runtime->Load32(rdram, ctx, stream + 8u);
            if (fileObject >= 0x00100000u && fileObject < 0x02000000u && (fileObject & 3u) == 0u)
            {
                const uint32_t dev = runtime->Load32(rdram, ctx, fileObject + 4u);
                if (dev >= 0x00100000u && dev < 0x02000000u)
                {
                    devState = runtime->Load8(rdram, ctx, dev + 2u);
                    devBase = runtime->Load32(rdram, ctx, dev + 0x20u);
                }
            }

            uint32_t tuple = state | (busy << 8) | (f45 << 16) | (f48 << 24);
            tuple = tuple * 16777619u ^ (f49 + 0x9E3779B9u);
            tuple = tuple * 16777619u ^ buf;
            tuple = tuple * 16777619u ^ doneBytes;
            tuple = tuple * 16777619u ^ (blocks + 0x85EBCA6Bu);
            tuple = tuple * 16777619u ^ (window + 0xC2B2AE35u);
            tuple = tuple * 16777619u ^ devState;
            if (tuple == sLastTuple)
            {
                ++sSame;
                if ((sSame % 400u) == 0u)
                {
                    std::fprintf(stderr,
                                 "[adxf-stall] step #%u unchanged x%u | state=%u busy=%u 45=%u 48=%u 49=%u"
                                 " buf=0x%08X done=%u blocks=%u win=%u dev=%u devBase=0x%X\n",
                                 call, sSame, state, busy, f45, f48, f49, buf, doneBytes, blocks, window, devState,
                                 devBase);
                }
            }
            else
            {
                sSame = 0u;
                sLastTuple = tuple;
            }
        }

        if (log)
        {
            dumpStream(rdram, ctx, runtime, stream, "step-out");
            std::fprintf(stderr, "[adxf] step #%u done pc=0x%08X\n", call, ctx->pc);
        }
    }

    // TOL_TRACE_CRI_TIME=1: CPU vs wall time for the CRI state machine FUN_001AB4F8, plus ADXF steps per
    // completed 2 KiB read. Thread CPU time comes from GetThreadTimes (the guest runs on the dispatcher
    // thread and its fibers), so preemption shows up as wall >> cpu.
#if defined(_WIN32)
    uint64_t threadCpuTimeNs()
    {
        FILETIME creation, exit, kernel, user;
        if (GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user))
        {
            ULARGE_INTEGER kernelTime, userTime;
            kernelTime.LowPart = kernel.dwLowDateTime;
            kernelTime.HighPart = kernel.dwHighDateTime;
            userTime.LowPart = user.dwLowDateTime;
            userTime.HighPart = user.dwHighDateTime;
            return (kernelTime.QuadPart + userTime.QuadPart) * 100ull;
        }
        return 0ull;
    }
#else
    uint64_t threadCpuTimeNs() { return 0ull; }
#endif

    constexpr uint32_t kCriStateMachinePc = 0x001AB5C8u;
    PS2Runtime::RecompiledFunction gCriStateOriginal = nullptr;
    uint64_t gCriStateCalls = 0u;
    uint64_t gCriStateWallNs = 0u;
    uint64_t gCriStateCpuNs = 0u;

    void criStateTimeProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const auto wall0 = std::chrono::steady_clock::now();
        const uint64_t cpu0 = threadCpuTimeNs();
        if (gCriStateOriginal != nullptr)
            gCriStateOriginal(rdram, ctx, runtime);
        const uint64_t cpu1 = threadCpuTimeNs();
        const auto wall1 = std::chrono::steady_clock::now();
        gCriStateWallNs += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(wall1 - wall0).count());
        gCriStateCpuNs += cpu1 - cpu0;
        ++gCriStateCalls;
        if ((gCriStateCalls % 100u) == 0u)
        {
            const double wallMs = static_cast<double>(gCriStateWallNs) / 1.0e6;
            const double cpuMs = static_cast<double>(gCriStateCpuNs) / 1.0e6;
            const double ratio =
                gCriStateWallNs != 0u ? static_cast<double>(gCriStateCpuNs) / static_cast<double>(gCriStateWallNs)
                                      : 0.0;
            const double stepsPerRead = gGameFileReadCount != 0u
                                            ? static_cast<double>(gAdxfStepCalls) /
                                                  static_cast<double>(gGameFileReadCount)
                                            : 0.0;
            std::fprintf(stderr,
                         "[cri-time] calls=%llu wall=%.1fms cpu=%.1fms cpu/wall=%.3f | steps=%u reads=%u "
                         "steps/read=%.2f\n",
                         static_cast<unsigned long long>(gCriStateCalls), wallMs, cpuMs, ratio, gAdxfStepCalls,
                         gGameFileReadCount, stepsPerRead);
        }
    }

    // FUN_001973A8 is the DVCI progress tick: it walks 16 handles at 0x00390738 (stride 0x44) and calls the credit
    // routine FUN_001972E0 for every handle whose byte 0 is 1. The pump runs it ~35x per run but the credit routine
    // is entered once, so the active flag the iterator sees is not the one the poll reports - this probe prints the
    // flags from inside the pump to settle it.
    constexpr uint32_t kDvciTickPc = 0x001973A8u;
    constexpr uint32_t kDvciHandleTable = 0x00390738u;
    constexpr uint32_t kDvciHandleStride = 0x44u;
    PS2Runtime::RecompiledFunction gDvciTickOriginal = nullptr;

    void dvciTickProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sTicks = 0u;
        const uint32_t tick = ++sTicks;
        if (tick <= 10u || (tick % 8u) == 0u)
        {
            std::fprintf(stderr, "[dvci] tick #%u flags:", tick);
            for (int slot = 0; slot < 16; ++slot)
            {
                const uint32_t record = kDvciHandleTable + static_cast<uint32_t>(slot) * kDvciHandleStride;
                const uint32_t b0 = runtime->Load8(rdram, ctx, record);
                if (b0 == 0u)
                    continue;
                std::fprintf(stderr, " [%d]0x%08X b0=%u b1=%u", slot, record, b0,
                             runtime->Load8(rdram, ctx, record + 1u));
            }
            std::fprintf(stderr, " | dvci handle=0x%08X\n", runtime->Load32(rdram, ctx, kDvciHandlePtr));

            // The done-vs-total question, read from inside the tick: FUN_0019EF58 only sets stream[+1] = 3 when
            // blocksDone (stream+0x58) reaches totalSectors (stream+0x14); until then it keeps arming blocks.
            const uint32_t handlePtr = runtime->Load32(rdram, ctx, kDvciHandlePtr);
            if (handlePtr >= 0x00100000u && handlePtr < 0x02000000u)
            {
                const uint32_t reader = runtime->Load32(rdram, ctx, handlePtr + 4u);
                if (reader >= 0x00100000u && reader < 0x02000000u)
                {
                    std::fprintf(stderr,
                                 "[dvci]   credit: handleState=%u consumed=%u transfer=%u | streamState=%u"
                                 " blocksDone=%u totalSectors=%u totalBytes=%08X doneBytes=%u pending=%u\n",
                                 runtime->Load8(rdram, ctx, handlePtr + 1u),
                                 runtime->Load32(rdram, ctx, handlePtr + 0x14u),
                                 runtime->Load32(rdram, ctx, handlePtr + 0x1Cu),
                                 runtime->Load8(rdram, ctx, reader + 1u), runtime->Load32(rdram, ctx, reader + 0x58u),
                                 runtime->Load32(rdram, ctx, reader + 0x14u),
                                 runtime->Load32(rdram, ctx, reader + 0x10u),
                                 runtime->Load32(rdram, ctx, reader + 0x34u), runtime->Load32(rdram, ctx, reader + 0x20u));
                }
            }
        }
        if (gDvciTickOriginal != nullptr)
            gDvciTickOriginal(rdram, ctx, runtime);
    }

    // ---------------------------------------------------------------------------------------------------------
    // CRI I/O LATENCY (TOL_CRI_IO_LATENCY=1) - diagnostic.
    //
    // FUN_00197940 pumps as `FUN_0019f468(); ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¾Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¾ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¾Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¦ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¾Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â¦ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¦ FUN_0019f468(); FUN_001973a8();` and the tick FUN_001973a8 (which
    // credits the DVCI handle) therefore samples the ADXF stream AFTER two stream pumps. Our file RPCs complete
    // synchronously, so a read goes 2 (reading) -> 3 (done) -> 2 (next read armed) inside one cycle and the tick
    // almost never observes 3: measured 1 observation in 148k polls, which is why the 430-entry AFS table freezes at
    // 255 entries. Real hardware takes milliseconds, so state 3 survives many pump cycles.
    //
    // This wrapper gives every completed device read one extra poll of latency (reports "busy" once, then "done"),
    // restoring the window the guest's state machine expects.
    constexpr uint32_t kCriDeviceStatusPc = 0x001ADAF8u;
    PS2Runtime::RecompiledFunction gCriStatusOriginal = nullptr;

    struct CriStatusDefer
    {
        uint32_t handle = 0u;
        bool deferred = false;
    };
    CriStatusDefer gCriStatusDefer[8] = {};

    void criStatusLatencyProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t handle = GPR_U32(ctx, 4);

        if (gCriStatusOriginal != nullptr)
            gCriStatusOriginal(rdram, ctx, runtime);

        const uint32_t status = GPR_U32(ctx, 2);
        if (status != 1u || handle == 0u)
            return;

        CriStatusDefer *slot = nullptr;
        for (CriStatusDefer &entry : gCriStatusDefer)
        {
            if (entry.handle == handle)
            {
                slot = &entry;
                break;
            }
            if (slot == nullptr && entry.handle == 0u)
                slot = &entry;
        }
        if (slot == nullptr)
            return;
        slot->handle = handle;

        if (!slot->deferred)
        {
            // First observation of "done": hold it one pump so the tick can still see state 3.
            slot->deferred = true;
            SET_GPR_U32(ctx, 2, 0u);
        }
        else
        {
            // Second observation: let the completion through.
            slot->deferred = false;
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // CRI DEVICE READ PROBE (TOL_TRACE_DVCI=1) - diagnostic.
    //
    // The DVCI device runs in ASYNCHRONOUS mode (DAT_003A7784 == 0): the read slot FUN_001ad850 starts a transfer,
    // stores handle[+2] = 2 (busy) and expects a completion to raise it to 1. The stream step FUN_0019ef58 only
    // credits blocks/bytes when the status it samples is exactly 1; status 3 is its discard branch. Logging the
    // entry state, the return value and the exit state shows whether a read was refused (busy) or accepted.
    constexpr uint32_t kCriDeviceReadPc = 0x001AD850u;
    PS2Runtime::RecompiledFunction gCriReadOriginal = nullptr;

    void criReadProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t handle = GPR_U32(ctx, 4);
        const uint32_t blocks = GPR_U32(ctx, 5);
        const uint32_t buffer = GPR_U32(ctx, 6);
        const bool valid = handle >= 0x00100000u && handle < 0x02000000u;
        const uint8_t before = valid ? runtime->Load8(rdram, ctx, handle + 2u) : 0u;

        if (gCriReadOriginal != nullptr)
            gCriReadOriginal(rdram, ctx, runtime);

        const uint32_t ret = GPR_U32(ctx, 2);
        const uint8_t after = valid ? runtime->Load8(rdram, ctx, handle + 2u) : 0u;
        static uint32_t sReads = 0u;
        if (++sReads <= 40u)
        {
            std::fprintf(stderr,
                         "[cri] read handle=0x%08X blocks=%u buf=0x%08X state=%u->%u ret=%u | pos=%u/%u mode=%u"
                         " | 18=%08X 1C=%08X 20=%08X 24=%08X\n",
                         handle, blocks, buffer, before, after, ret,
                         valid ? runtime->Load32(rdram, ctx, handle + 0x0Cu) : 0u,
                         valid ? runtime->Load32(rdram, ctx, handle + 0x08u) : 0u,
                         valid ? runtime->Load8(rdram, ctx, handle + 0x44u) : 0u,
                         valid ? runtime->Load32(rdram, ctx, handle + 0x18u) : 0u,
                         valid ? runtime->Load32(rdram, ctx, handle + 0x1Cu) : 0u,
                         valid ? runtime->Load32(rdram, ctx, handle + 0x20u) : 0u,
                         valid ? runtime->Load32(rdram, ctx, handle + 0x24u) : 0u);
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // ADXF READ STEP PROBE (TOL_TRACE_DVCI=1) - diagnostic.
    //
    // The field layout has two structs that share offsets, which made this look contradictory for a long time:
    //   * the DVCI *handle* (lVar3) uses +0x0C = total blocks, +0x14 = consumed blocks, +0x1C = this arm's blocks,
    //     +1 = handle state (2 armed / 3 done), +8 = transfer buffer;
    //   * the ADXF *stream* (handle+4) uses +0x14 = total blocks, +0x58 = blocks done, +0x34 = bytes done in this
    //     arm, +0x5C = arm blocks, +8 = open file object, +1 = stream state, +0x45 open req, +0x46 close req,
    //     +0x48 abort req, +0x49 file open.
    // FUN_0019EF58 only raises stream[+1] = 3 once (+0x34 >> 11) >= +0x5C, and it needs stream+8 (the open file
    // object) to actually transfer. Logging entry/exit for the MAP.AFS stream shows which branch returns early.
    constexpr uint32_t kAdxfReadStepPc = 0x0019EF58u;
    constexpr uint32_t kMapAfsStream = 0x0039EE48u;
    PS2Runtime::RecompiledFunction gAdxfReadStepOriginal = nullptr;

    void adxfReadStepProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t stream = GPR_U32(ctx, 4);
        static uint32_t sCalls = 0u;
        ++sCalls;
        const bool want = (stream == kMapAfsStream) && (sCalls <= 6u || (sCalls % 200u) == 0u);

        auto snap = [&](const char *phase) {
            if (!want)
                return;
            std::fprintf(stderr,
                         "[adxf-read] #%u %s | st=%u busy=%u 45=%u 46=%u 47=%u 48=%u 49=%u"
                         " | 08=%08X 14=%u 1C=%u 20=%u 30=%u 34=%u 40=%u 58=%u 5C=%u\n",
                         sCalls, phase, runtime->Load8(rdram, ctx, stream + 1u),
                         runtime->Load8(rdram, ctx, stream + 2u), runtime->Load8(rdram, ctx, stream + 0x45u),
                         runtime->Load8(rdram, ctx, stream + 0x46u), runtime->Load8(rdram, ctx, stream + 0x47u),
                         runtime->Load8(rdram, ctx, stream + 0x48u), runtime->Load8(rdram, ctx, stream + 0x49u),
                         runtime->Load32(rdram, ctx, stream + 8u), runtime->Load32(rdram, ctx, stream + 0x14u),
                         runtime->Load32(rdram, ctx, stream + 0x1Cu), runtime->Load32(rdram, ctx, stream + 0x20u),
                         runtime->Load32(rdram, ctx, stream + 0x30u), runtime->Load32(rdram, ctx, stream + 0x34u),
                         runtime->Load32(rdram, ctx, stream + 0x40u), runtime->Load32(rdram, ctx, stream + 0x58u),
                         runtime->Load32(rdram, ctx, stream + 0x5Cu));
        };

        snap("in ");
        if (gAdxfReadStepOriginal != nullptr)
            gAdxfReadStepOriginal(rdram, ctx, runtime);
        snap("out");
    }

    // ---------------------------------------------------------------------------------------------------------
    // ADXF ARM DISPATCH PROBE (TOL_TRACE_DVCI=1) - diagnostic.
    //
    // FUN_00196DB0 arms one read arm on the DVCI handle: it resets the stream to state 1 (FUN_0019EEC8 ->
    // FUN_0019EE60), computes handle[0x1C] = handle[0xC] - handle[0x14], and arms the stream with
    // handle[0x1C] blocks (FUN_0019EE18 -> FUN_0019EDA0 sets stream state 2 and stream[0x5C] = arm blocks).
    // If handle[0xC] <= handle[0x14] the arm is empty and the handle jumps straight to state 3 without ever
    // arming the stream, which is exactly the "handle done, stream still state 1" combination we saw.
    constexpr uint32_t kAdxfArmPc = 0x00196DB0u;
    PS2Runtime::RecompiledFunction gAdxfArmOriginal = nullptr;

    void adxfArmProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t handle = GPR_U32(ctx, 4);
        const uint32_t blocks = GPR_U32(ctx, 5);
        static uint32_t sCalls = 0u;
        ++sCalls;
        if ((sCalls <= 5u || (sCalls % 50u) == 0u) && handle >= 0x00100000u && handle < 0x02000000u)
        {
            const uint32_t stream = runtime->Load32(rdram, ctx, handle + 4u);
            std::fprintf(stderr,
                         "[adxf-arm] #%u handle=0x%08X blocks=%u buf=0x%08X stream=0x%08X"
                         " | h1=%u hC=%u h14=%u h1C=%u h2C=%u | s1=%u s08=%08X s14=%u s5C=%u s49=%u\n",
                         sCalls, handle, blocks, GPR_U32(ctx, 6), stream,
                         runtime->Load8(rdram, ctx, handle + 1u), runtime->Load32(rdram, ctx, handle + 0xCu),
                         runtime->Load32(rdram, ctx, handle + 0x14u), runtime->Load32(rdram, ctx, handle + 0x1Cu),
                         runtime->Load32(rdram, ctx, handle + 0x2Cu), runtime->Load8(rdram, ctx, stream + 1u),
                         runtime->Load32(rdram, ctx, stream + 8u), runtime->Load32(rdram, ctx, stream + 0x14u),
                         runtime->Load32(rdram, ctx, stream + 0x5Cu), runtime->Load8(rdram, ctx, stream + 0x49u));
        }
        if (gAdxfArmOriginal != nullptr)
            gAdxfArmOriginal(rdram, ctx, runtime);
    }

    // ---------------------------------------------------------------------------------------------------------
    // ASYNC LOAD JOB PROBE (TOL_TRACE_LOAD=1) - diagnostic.
    //
    // FUN_001EC670 runs five sequential load stages:
    //     job = FUN_001EC9A0(stage, resourceId, 1);
    //     while (FUN_0027BFF0(job) == 0) { FUN_00151FF0(0); FUN_0019A080(); FUN_001EE060(); FUN_001392D0(); }
    // FUN_001EC9F0 creates the job and starts it with FUN_001F72F0; FUN_0027BFF0 is just `*job == 2`.
    // If a stage never reaches state 2 the startup blocks inside FUN_001EC670 (reached from FUN_00164EA0
    // via FUN_00166870) and the frame loop never advances. These probes show which stage hangs and the
    // job's live state word.
    constexpr uint32_t kLoadStartPc = 0x001EC9F0u;
    constexpr uint32_t kLoadStatusPc = 0x0027BFF0u;
    constexpr uint32_t kResourceLookupPc = 0x003710C0u;
    constexpr uint32_t kTransferSubmitPc = 0x001F8BE0u;
    PS2Runtime::RecompiledFunction gLoadStartPrev = nullptr;
    PS2Runtime::RecompiledFunction gLoadStatusPrev = nullptr;
    PS2Runtime::RecompiledFunction gResourceLookupPrev = nullptr;
    PS2Runtime::RecompiledFunction gTransferSubmitPrev = nullptr;

    bool loadTraceEnabled()
    {
        static const bool enabled = std::getenv("TOL_TRACE_LOAD") != nullptr;
        return enabled;
    }

    void loadStartProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t resId = GPR_U32(ctx, 4);
        const uint32_t resource = GPR_U32(ctx, 5);
        const uint32_t flag = GPR_U32(ctx, 6);
        if (gLoadStartPrev != nullptr)
            gLoadStartPrev(rdram, ctx, runtime);
        if (loadTraceEnabled())
        {
            const uint32_t job = GPR_U32(ctx, 2);
            const uint32_t state = (job >= 0x00100000u && job < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, job)
                                                                             : 0xFFFFFFFFu;
            std::fprintf(stderr, "[load] start res=%u resource=0x%08X flag=%u -> job=0x%08X state=%u\n", resId,
                         resource, flag, job, state);
        }
    }

    void loadStatusProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t job = GPR_U32(ctx, 4);
        static uint32_t sCalls = 0u;
        static uint32_t sLastJob = 0u;
        static uint32_t sLastState = 0xFFFFFFFFu;
        ++sCalls;
        const uint32_t state = (job >= 0x00100000u && job < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, job)
                                                                         : 0xFFFFFFFFu;
        if (loadTraceEnabled() && (sCalls <= 10u || job != sLastJob || state != sLastState ||
                                   (sCalls % 500u) == 0u))
        {
            std::fprintf(stderr, "[load] status #%u job=0x%08X state=%u\n", sCalls, job, state);
            sLastJob = job;
            sLastState = state;
        }
        if (gLoadStatusPrev != nullptr)
            gLoadStatusPrev(rdram, ctx, runtime);
    }

    // FUN_003710C0(id) = *(u32*)(table + 0x10 + id*4) >> 2, where table = *(gp - 0x7534). Printing the table
    // pointer and the raw entry tells a missing resource table (null pointer -> reads address 0x20) apart from a
    // genuine asset id.
    void resourceLookupProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t id = GPR_U32(ctx, 4);
        const uint32_t gp = GPR_U32(ctx, 28);
        const uint32_t slot = ADD32(gp, 4294937292u); // gp - 0x7534
        const uint32_t table = runtime->Load32(rdram, ctx, slot);
        if (gResourceLookupPrev != nullptr)
            gResourceLookupPrev(rdram, ctx, runtime);
        if (loadTraceEnabled())
        {
            const uint32_t result = GPR_U32(ctx, 2);
            uint32_t entry = 0xFFFFFFFFu;
            if (table >= 0x00100000u && table < PS2_RAM_SIZE)
                entry = runtime->Load32(rdram, ctx, table + 0x10u + id * 4u);
            std::fprintf(stderr,
                         "[load] resource id=%u gp=0x%08X slot=0x%08X table=0x%08X entry=0x%08X -> 0x%08X\n", id,
                         gp, slot, table, entry, result);
        }
    }

    // FUN_001F8BE0 queues one 0x2C-byte transfer descriptor at 0x4A72C0 + slot*0x2C. The descriptor built by
    // FUN_001f82f0 carries id at +4, byte size at +0x10 and the destination guest pointer at +0x1C. The
    // transfer itself is a VIF1 DMA unpack; the status byte (+2) starts at 2 and is only cleared by the DMA
    // completion ISR, which this port never runs - hence the forced "done". Logging the descriptor shows
    // whether real data was expected (nonzero size) while the destination stays untouched.
    void transferSubmitProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t desc = GPR_U32(ctx, 4);
        const bool valid = desc >= 0x00100000u && desc < PS2_RAM_SIZE && (desc & 3u) == 0u;
        const uint32_t id = valid ? runtime->Load32(rdram, ctx, desc + 4u) : 0u;
        const uint32_t size = valid ? runtime->Load32(rdram, ctx, desc + 0x10u) : 0u;
        const uint32_t dest = valid ? runtime->Load32(rdram, ctx, desc + 0x1Cu) : 0u;
        const uint32_t type = valid ? runtime->Load8(rdram, ctx, desc + 2u) : 0u;
        if (gTransferSubmitPrev != nullptr)
            gTransferSubmitPrev(rdram, ctx, runtime);
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (loadTraceEnabled() && sCalls <= 12u)
        {
            const uint32_t handle = GPR_U32(ctx, 2);
            std::fprintf(stderr,
                         "[load] submit #%u type=%u id=%u size=%u dest=0x%08X -> handle=0x%08X\n", sCalls, type,
                         id, size, dest, handle);
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // TRANSFER DESCRIPTOR TRACKER (TOL_TRACE_LOAD=1) - diagnostic.
    //
    // Descriptors live at 0x4A72C0 + slot*0x2C: +1 kind, +2 status (2 queued / 1 busy / 0 done), +4 id,
    // +8 handle, +0x10 size, +0x1C dest, +0x20 mode. FUN_001f8DA0 is the reap: it is called with the
    // descriptor pointer right after the handler returns, and pops it from the queue. Logging the descriptor
    // on reap - plus a snapshot of every live slot at each handler entry - shows which request actually
    // completes and where the other one is stuck.
    constexpr uint32_t kReapPc = 0x001F8DA0u;
    constexpr uint32_t kDescBase = 0x004A72C0u;
    constexpr uint32_t kDescStride = 0x2Cu;
    constexpr uint32_t kDescSlots = 16u;
    PS2Runtime::RecompiledFunction gReapPrev = nullptr;
    PS2Runtime::RecompiledFunction gTransferHandlerPrev = nullptr;

    void dumpDescriptor(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const char *tag, uint32_t desc)
    {
        const bool valid = desc >= 0x00100000u && desc < PS2_RAM_SIZE && (desc & 3u) == 0u;
        if (!valid)
        {
            std::fprintf(stderr, "[xfer] %s desc=0x%08X (invalid)\n", tag, desc);
            return;
        }
        std::fprintf(stderr,
                     "[xfer] %s desc=0x%08X kind=%u status=%u id=%u handle=0x%08X size=%u dest=0x%08X\n", tag,
                     desc, runtime->Load8(rdram, ctx, desc + 1u), runtime->Load8(rdram, ctx, desc + 2u),
                     runtime->Load32(rdram, ctx, desc + 4u), runtime->Load32(rdram, ctx, desc + 8u),
                     runtime->Load32(rdram, ctx, desc + 0x10u), runtime->Load32(rdram, ctx, desc + 0x1Cu));
    }

    void dumpLiveDescriptors(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const char *tag)
    {
        for (uint32_t slot = 0; slot < kDescSlots; ++slot)
        {
            const uint32_t desc = kDescBase + slot * kDescStride;
            const uint32_t status = runtime->Load8(rdram, ctx, desc + 2u);
            const uint32_t queued = runtime->Load8(rdram, ctx, desc);
            if (status == 0u && queued == 0u)
                continue;
            char label[32];
            std::snprintf(label, sizeof(label), "%s[%u]", tag, slot);
            dumpDescriptor(rdram, ctx, runtime, label, desc);
        }
    }

    void reapProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t desc = GPR_U32(ctx, 4);
        if (loadTraceEnabled())
        {
            dumpDescriptor(rdram, ctx, runtime, "reap-in ", desc);
            dumpLiveDescriptors(rdram, ctx, runtime, "before");
        }
        if (gReapPrev != nullptr)
            gReapPrev(rdram, ctx, runtime);
        if (loadTraceEnabled())
            dumpDescriptor(rdram, ctx, runtime, "reap-out", desc);
    }

    void transferHandlerEntryProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (loadTraceEnabled())
            dumpLiveDescriptors(rdram, ctx, runtime, "handler-entry");
        if (gTransferHandlerPrev != nullptr)
            gTransferHandlerPrev(rdram, ctx, runtime);
    }

    // ---------------------------------------------------------------------------------------------------------
    // TRANSFER STATUS WAIT (always installed) - fix.
    //
    // FUN_001660A0 loads the boot script like this:
    //     v = FUN_001f72f0(0, buf, 0);              // queue the transfer
    //     while (FUN_001f8480(v) != 0) FUN_0015231C();
    //     *flag = 1;
    // FUN_001f8480 returns the descriptor status byte (+2): 2 queued, 1 busy, 0 done. It used to be stubbed
    // to always report done, which set the flag before the 1,252,176-byte transfer into 0x01523010 had landed,
    // so FUN_00166120 read an empty script (count = 0). Reporting the real status alone deadlocked, because
    // the wait only yields and nothing pumped the transfer.
    //
    // This wrapper reports the REAL status and, while the descriptor is still pending, runs the guest
    // scheduler (FUN_00151FF0) so worker 2 and the transfer handler make progress. Guest code stays in charge;
    // if the scheduler is preempted we keep its resume PC and return without fabricating a status.
    constexpr uint32_t kStatusThunkPc = 0x001F7310u; // thunk_FUN_001f8480 ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¾Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¾ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¾Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¦ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¾Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â¦ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â what FUN_001660A0 calls
    constexpr uint32_t kStatusRealPc = 0x001F8480u;  // the status function itself
    constexpr uint32_t kSchedEntryPc = 0x00151FF0u;  // guest scheduler entry
    PS2Runtime::RecompiledFunction gStatusThunkPrev = nullptr;
    PS2Runtime::RecompiledFunction gStatusRealPrev = nullptr;
    PS2Runtime::RecompiledFunction gSchedEntryFn = nullptr;
    bool gInStatusWait = false;
    uint32_t gStatusWaits = 0u;

    void drivePendingTransfer(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                              PS2Runtime::RecompiledFunction prev, uint32_t entryPc)
    {
        const uint32_t savedRa = GPR_U32(ctx, 31);
        const uint32_t handle = GPR_U32(ctx, 4);

        if (handle != 0u && !gInStatusWait && gSchedEntryFn != nullptr)
        {
            const uint32_t slot = handle & 0x3Fu;
            const uint32_t desc = 0x004A72C0u + slot * 0x2Cu;
            if (runtime->Load32(rdram, ctx, desc + 8u) == handle)
            {
                const uint32_t status = runtime->Load8(rdram, ctx, desc + 2u);
                if (status != 0u)
                {
                    gInStatusWait = true;
                    ++gStatusWaits;
                    if (std::getenv("TOL_TRACE_LOAD") != nullptr && gStatusWaits <= 8u)
                    {
                        std::fprintf(stderr,
                                     "[xfer] status-wait #%u slot=%u status=%u -> pumping guest scheduler\n",
                                     gStatusWaits, slot, status);
                    }
                    SET_GPR_U32(ctx, 31, savedRa);
                    SET_GPR_U32(ctx, 4, 0u);
                    ctx->pc = kSchedEntryPc;
                    gSchedEntryFn(rdram, ctx, runtime);
                    gInStatusWait = false;
                    if (ctx->pc != savedRa)
                    {
                        // Preempted inside the scheduler: keep its resume point.
                        SET_GPR_U32(ctx, 31, savedRa);
                        return;
                    }
                }
            }
        }

        if (prev != nullptr)
        {
            SET_GPR_U32(ctx, 31, savedRa);
            ctx->pc = entryPc;
            prev(rdram, ctx, runtime);
            if (ctx->pc != savedRa)
            {
                SET_GPR_U32(ctx, 31, savedRa);
                return;
            }
        }
        SET_GPR_U32(ctx, 31, savedRa);
        ctx->pc = savedRa;
    }

    void statusThunkWait(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        drivePendingTransfer(rdram, ctx, runtime, gStatusThunkPrev, kStatusThunkPc);
    }

    void statusRealWait(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        drivePendingTransfer(rdram, ctx, runtime, gStatusRealPrev, kStatusRealPc);
    }

    // ---------------------------------------------------------------------------------------------------------
    // TRANSFER LOCK (always installed) - fix.
    //
    // FUN_001f7390 opens the transfer handler with a yield-spinlock:
    //     while (iGpffff8780 != 0) FUN_0015231C();
    //     iGpffff8780 = 1;  ... reset decoder state ...
    // The handler is long-running and can be preempted at a cooperative checkpoint while holding it; the port
    // then re-enters the handler, sees the lock still set and spins forever (observed: 0x1F8530 entered 22x,
    // never reaching FUN_00196b88/FUN_001970e8). Everything here runs on one guest thread, so the lock can
    // only ever be stale, never genuinely contended - clear it before acquiring.
    constexpr uint32_t kTransferLockPc = 0x001F7390u;
    constexpr uint32_t kTransferLockAddr = 0x003DB370u; // gp - 0x7880 (iGpffff8780)
    PS2Runtime::RecompiledFunction gTransferLockPrev = nullptr;
    uint32_t gStaleLocksCleared = 0u;

    void transferLockProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t held = runtime->Load32(rdram, ctx, kTransferLockAddr);
        if (held != 0u)
        {
            ++gStaleLocksCleared;
            if (std::getenv("TOL_TRACE_LOAD") != nullptr && gStaleLocksCleared <= 8u)
            {
                std::fprintf(stderr, "[load] clearing stale transfer lock (was %u, clear #%u)\n", held,
                             gStaleLocksCleared);
            }
            runtime->Store32(rdram, ctx, kTransferLockAddr, 0u);
        }
        if (gTransferLockPrev != nullptr)
            gTransferLockPrev(rdram, ctx, runtime);
    }

    // ---------------------------------------------------------------------------------------------------------
    // YIELD PUMP (always installed) - fix.
    //
    // The whole asset path waits by yielding: FUN_001f8530 (transfer handler) loops
    //     while (desc[2] != 3) { ...; if (FUN_00197668(dvci) == 3 && ...) goto done; FUN_0015231C(); }
    // and FUN_001660A0 waits `while (FUN_001f8480(h) != 0) FUN_0015231C();`. On hardware FUN_0015231C is the
    // thread yield, so the CRI/DVCI pump runs on another context and the read retires. This port has no
    // scheduler, so yielding did nothing and the reads never completed - which is why the boot script transfer
    // (id 0, 1,252,176 bytes into 0x01523010) never landed and FUN_001f8480 had to be force-completed.
    //
    // Make the yield do what the scheduler would: run the DVCI/ADXF pump (FUN_00197940) before returning.
    // Guarded against re-entry, since the pump itself can reach the yield again.
    constexpr uint32_t kYieldPc = 0x0015231Cu;
    constexpr uint32_t kDvciPumpPc = 0x00197940u;
    PS2Runtime::RecompiledFunction gYieldPrev = nullptr;
    PS2Runtime::RecompiledFunction gDvciPumpFn = nullptr;
    uint32_t gYieldPumpCount = 0u;

    void yieldPump(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static bool sInYieldPump = false;
        const uint32_t savedRa = GPR_U32(ctx, 31);

        // Original context save (harmless bookkeeping: spills registers into the per-thread slot).
        if (gYieldPrev != nullptr)
        {
            SET_GPR_U32(ctx, 31, savedRa);
            ctx->pc = kYieldPc;
            gYieldPrev(rdram, ctx, runtime);
            if (ctx->pc != savedRa)
            {
                // Preempted inside the save: keep its resume point.
                SET_GPR_U32(ctx, 31, savedRa);
                return;
            }
        }

        if (!sInYieldPump && gDvciPumpFn != nullptr)
        {
            sInYieldPump = true;
            ++gYieldPumpCount;
            SET_GPR_U32(ctx, 31, savedRa);
            ctx->pc = kDvciPumpPc;
            gDvciPumpFn(rdram, ctx, runtime);
            sInYieldPump = false;
            // A cooperative checkpoint inside the pump (observed: FUN_001AD220, the DVCI completion poll)
            // bails out with ctx->pc at the resume point. Overwriting it here is what kept restarting the
            // transfer handler from scratch - it re-took its spinlock and bailed again, never reaching
            // FUN_00196b88. Preserve the resume point instead.
            if (ctx->pc != savedRa)
            {
                SET_GPR_U32(ctx, 31, savedRa);
                return;
            }
            if (std::getenv("TOL_TRACE_LOAD") != nullptr)
            {
                static uint32_t sLogged = 0u;
                ++sLogged;
                if (sLogged <= 8u || (sLogged % 200000u) == 0u)
                {
                    std::fprintf(stderr, "[load] yield-pump #%u (total %u) ra=0x%08X\n", sLogged,
                                 gYieldPumpCount, savedRa);
                }
            }
        }

        // THE SAME FRAME PUMP THE APP LOOP RUNS (FUN_0019A080). The boot/fade/hold loops wait by yielding,
        // and the transfer that retires their read is normally drained by the frame tick FUN_001392D0, which
        // only runs from the app loop - i.e. exactly the code the waiting loop is blocking. On the EE the
        // other runnable thread drains it; here the yield has to. Same contract as frameStartFix: a queued
        // invocation with sp=ra=0, because the pump chain is emitted as direct C++ tail calls.
        // The hold loop before the opening movie spins ~900 frames, so without this the MOVIE.AFS read never
        // retires, its status byte stays 0, and the loop times out instead of starting playback.
        static const bool sYieldXfer = std::getenv("TOL_YIELD_XFER") == nullptr;
        if (sYieldXfer)
        {
            constexpr uint32_t kXferHandle = 0x00390738u;
            constexpr uint32_t kXferPumpEntry = 0x0019A080u;
            const uint32_t dev = runtime->Load32(rdram, ctx, kXferHandle + 0x04u);
            const bool devOk = dev >= 0x00100000u && dev < 0x02000000u;
            if (devOk && runtime->Load8(rdram, ctx, dev + 2u) != 1u &&
                runtime->lookupFunction(kXferPumpEntry) != nullptr)
            {
                static auto sLastQueue = std::chrono::steady_clock::time_point{};
                const auto now = std::chrono::steady_clock::now();
                if (sLastQueue.time_since_epoch().count() == 0 || now - sLastQueue >= std::chrono::milliseconds(10))
                {
                    sLastQueue = now;
                    GuestInvocation invocation{};
                    invocation.kind = GuestInvocationKind::Interrupt;
                    invocation.context = *ctx;
                    invocation.context.pc = kXferPumpEntry;
                    SET_GPR_U32(&invocation.context, 29, 0u);
                    SET_GPR_U32(&invocation.context, 31, 0u);
                    runtime->eeScheduler().queueInvocation(std::move(invocation));
                    static uint32_t sQueued = 0u;
                    ++sQueued;
                    if (std::getenv("TOL_TRACE_LOAD") != nullptr && (sQueued <= 8u || (sQueued % 64u) == 0u))
                    {
                        std::fprintf(stderr, "[xfer] yield-pump-queue #%u dev=0x%08X st=%u done=%u\n",
                                     sQueued, dev, runtime->Load8(rdram, ctx, dev + 1u),
                                     runtime->Load32(rdram, ctx, dev + 0x58u));
                    }
                }
            }
        }

        SET_GPR_U32(ctx, 31, savedRa);
        ctx->pc = savedRa;
    }

    // ---------------------------------------------------------------------------------------------------------
    // YIELD TRANSFER QUEUE (guest microkernel path).
    //
    // The guest microkernel yield (0x15231C) always diverts to the run loop, so nothing can be appended after it.
    // The transfer pump that retires an armed read is FUN_0019A080, queued by the frame tick FUN_001392D0 - and
    // FUN_001392D0 runs only from the app loop, which the boot/fade/hold loops block while they yield. On the EE
    // another runnable thread drains the read; here the only cooperative point is the yield itself.
    // Queue the same pump (same sp=ra=0 contract as frameStartFix) BEFORE entering the real yield row, so the
    // scheduler picks it up at the next checkpoint.
    PS2Runtime::RecompiledFunction gYieldQueuePrev = nullptr;
    uint32_t gYieldQueueCount = 0u;

    void yieldQueueFix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnabled = std::getenv("TOL_YIELD_XFER") == nullptr;
        if (sEnabled)
        {
            constexpr uint32_t kXferHandle = 0x00390738u;
            constexpr uint32_t kXferPumpEntry = 0x0019A080u;
            const uint32_t dev = runtime->Load32(rdram, ctx, kXferHandle + 0x04u);
            const bool devOk = dev >= 0x00100000u && dev < 0x02000000u;
            if (devOk && runtime->Load8(rdram, ctx, dev + 2u) != 1u &&
                runtime->lookupFunction(kXferPumpEntry) != nullptr)
            {
                static auto sLastQueue = std::chrono::steady_clock::time_point{};
                const auto now = std::chrono::steady_clock::now();
                if (sLastQueue.time_since_epoch().count() == 0 || now - sLastQueue >= std::chrono::milliseconds(10))
                {
                    sLastQueue = now;
                    GuestInvocation invocation{};
                    invocation.kind = GuestInvocationKind::Interrupt;
                    invocation.context = *ctx;
                    invocation.context.pc = kXferPumpEntry;
                    SET_GPR_U32(&invocation.context, 29, 0u);
                    SET_GPR_U32(&invocation.context, 31, 0u);
                    runtime->eeScheduler().queueInvocation(std::move(invocation));
                    ++gYieldQueueCount;
                    if (std::getenv("TOL_TRACE_LOAD") != nullptr &&
                        (gYieldQueueCount <= 8u || (gYieldQueueCount % 64u) == 0u))
                    {
                        std::fprintf(stderr, "[xfer] yield-queue #%u dev=0x%08X st=%u busy=%u done=%u\n",
                                     gYieldQueueCount, dev, runtime->Load8(rdram, ctx, dev + 1u),
                                     runtime->Load8(rdram, ctx, dev + 2u),
                                     runtime->Load32(rdram, ctx, dev + 0x58u));
                    }
                }
            }
        }
        if (gYieldQueuePrev != nullptr)
        {
            ctx->pc = kYieldPc;
            gYieldQueuePrev(rdram, ctx, runtime);
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // 0x2DF6D0 - the entry+6 producer. At 0x2DF7A0..0x2DF7BC it forms 0x4E9146 + s0 and stores v1 there
    // (`sh $v1, 0($v0)` in the delay slot of `jal 0x233BF0`), i.e. it writes the u16 that FUN_002E0820 hands to
    // phase 1 as *out. PCSX2 has 0xFF0E in entry0+6 at the title; the port has 0, which is why the reader
    // returns 1 with a zero payload and phase 1 never advances.
    // ---------------------------------------------------------------------------------------------------------
    // FRAME / CONTEXT ORDERING TRACE (TOL_TRACE_ORDER)
    //
    // The remaining question is not *what* writes the job table but *when*, per frame, and from which guest
    // context. Guest sp identifies the context reliably: each guest thread has its own stack, so sp separates
    // the loader main thread, the AppCell daemon (TCB slot 3 = 0x407790, entry 0x164F40) and the app job
    // (TCB slot 4 = 0x4079A0, entry 0x165210). A shared sequence counter makes the log a total order across
    // every probe, and the frame counter (bumped in the per-frame update 0x165E70) buckets it into frames.
    static uint32_t sOrderSeq = 0u;
    static uint32_t sOrderFrame = 0u;

    void orderEvent(const char *tag, R5900Context *ctx)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        if (!sEnv)
        {
            return;
        }
        // Classification by tag, so the log stays readable: the dispatcher spins hundreds of iterations before it
        // dispatches anything, and "read" polls forever after the stall. Log:
        //   spin     ("iter", "dispA", "dispB") -> first 10, then every 40th once a landmark has been seen
        //   poll     ("read")                   -> first 12 only
        //   landmark (everything else)          -> always
        // Tag[1] distinguishes "iter"/"dispA"/"dispB" from "daemon"/"appjob"/"frame"/"claim"/"submit".
        const bool isSpin = (tag[1] == 'i' || tag[1] == 't');
        const bool isPoll = (tag[0] == 'r');
        static uint32_t sLandmarks = 0u;
        static uint32_t sSpinLogs = 0u;
        static uint32_t sPollLogs = 0u;
        if (isSpin)
        {
            const uint32_t n = sSpinLogs++;
            const bool keep = (sLandmarks == 0u) ? (n < 10u) : ((n % 40u) == 0u);
            if (!keep)
            {
                return;
            }
        }
        else if (isPoll)
        {
            if (sPollLogs++ >= 12u)
            {
                return;
            }
        }
        else
        {
            ++sLandmarks;
        }
        ++sOrderSeq;
        if (sOrderSeq > 800u)
        {
            return;
        }
        std::fprintf(stderr, "[order] #%u f%u %-7s sp=0x%08X ra=0x%08X a0=0x%08X a1=0x%08X\n", sOrderSeq, sOrderFrame,
                     tag, GPR_U32(ctx, 29), GPR_U32(ctx, 31), GPR_U32(ctx, 4), GPR_U32(ctx, 5));
    }

    PS2Runtime::RecompiledFunction gOrdFramePrev = nullptr;
    PS2Runtime::RecompiledFunction gOrdDaemonPrev = nullptr;
    PS2Runtime::RecompiledFunction gOrdAppJobPrev = nullptr;
    PS2Runtime::RecompiledFunction gOrdSubmitPrev = nullptr;
    PS2Runtime::RecompiledFunction gOrdReadPrev = nullptr;

    void orderFrameProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++sOrderFrame;
        orderEvent("frame", ctx);
        // TCB health, so "the daemon never runs" can be told apart from "the daemon runs and does nothing".
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        if (sEnv && (sOrderFrame <= 3u || (sOrderFrame % 240u) == 0u))
        {
            std::fprintf(stderr, "[tcb] f%u slot3@0x407790 state=%u prio=%u | slot4@0x4079A0 state=%u prio=%u\n",
                         sOrderFrame, static_cast<unsigned>(runtime->Load8(rdram, ctx, 0x00407790u + 0x1F0u)),
                         runtime->Load32(rdram, ctx, 0x00407790u + 0x1F4u),
                         static_cast<unsigned>(runtime->Load8(rdram, ctx, 0x004079A0u + 0x1F0u)),
                         runtime->Load32(rdram, ctx, 0x004079A0u + 0x1F4u));
        }
        if (gOrdFramePrev != nullptr)
        {
            gOrdFramePrev(rdram, ctx, runtime);
        }
    }

    void orderDaemonProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        orderEvent("daemon", ctx);
        if (gOrdDaemonPrev != nullptr)
        {
            gOrdDaemonPrev(rdram, ctx, runtime);
        }
    }

    void orderAppJobProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        orderEvent("appjob", ctx);
        if (gOrdAppJobPrev != nullptr)
        {
            gOrdAppJobPrev(rdram, ctx, runtime);
        }
    }

    void orderSubmitProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        orderEvent("submit", ctx);
        if (gOrdSubmitPrev != nullptr)
        {
            gOrdSubmitPrev(rdram, ctx, runtime);
        }
    }

    void orderReadProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        orderEvent("read", ctx);
        if (gOrdReadPrev != nullptr)
        {
            gOrdReadPrev(rdram, ctx, runtime);
        }
    }

    PS2Runtime::RecompiledFunction gOrdIterPrev = nullptr;
    PS2Runtime::RecompiledFunction gOrdDispAPrev = nullptr;
    PS2Runtime::RecompiledFunction gOrdDispBPrev = nullptr;

    // FUN_00151E90 is one guest pump loop:
    //   0x151F78  jal func_15243C   <- iteration top
    //   0x151F80  jal func_152200   <- service A
    //   0x151F88  jal func_15253C   <- service B
    //   0x151FC0  jalr $v0          <- dispatch one TCB entry, delay slot 0x151FC4: a0 = s0 + 0x1C0
    //   0x151FC8  b   0x151F78      <- loop back edge
    //
    // ra arithmetic decides which service reaches the submit row: the row was entered with ra=0x151F88, and MIPS
    // jal sets ra = pc + 8, so that is the call at 0x151F80 (service A) tail-jumping into the 0x2E0880 chain.
    // A dispatch at 0x151FC0 would have produced ra=0x151FC8 instead. 0x151FC8 is only a branch, so an
    // iteration is observed through its top marker (0x151F78) rather than by hooking the branch itself.
    void orderIterProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        orderEvent("iter", ctx);
        if (gOrdIterPrev != nullptr)
        {
            gOrdIterPrev(rdram, ctx, runtime);
        }
    }

    // One-shot dump of "addr,len,path" (no %u) into a file.
    bool dumpRamOnce(const char *spec, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                     const char *path)
    {
        const char *c1 = std::strchr(spec, ',');
        const char *c2 = c1 != nullptr ? std::strchr(c1 + 1, ',') : nullptr;
        if (c1 == nullptr || c2 == nullptr)
        {
            return false;
        }
        const uint32_t addr = static_cast<uint32_t>(std::strtoul(spec, nullptr, 0));
        const uint32_t len = static_cast<uint32_t>(std::strtoul(c1 + 1, nullptr, 0));
        std::FILE *fp = std::fopen(path, "wb");
        if (fp == nullptr)
        {
            std::fprintf(stderr, "[ramdump] cannot open %s\n", path);
            return false;
        }
        std::vector<uint8_t> bytes(len);
        for (uint32_t i = 0u; i < len; ++i)
            bytes[i] = runtime->Load8(rdram, ctx, (addr + i) & 0x01FFFFFFu);
        std::fwrite(bytes.data(), 1u, bytes.size(), fp);
        std::fclose(fp);
        std::fprintf(stderr, "[ramdump] scene-start 0x%08X..0x%08X -> %s\n", addr, addr + len, path);
        return true;
    }

    // TOL_DUMP_UNITS="addr,len,dir": heap snapshots at the three loader-unit boundaries (FUN_00204240 entry and
    // return, keyed by the unit's mode at +0x14). Those are guest milestones the reference emulator reaches at
    // exactly the same points, so the two sides are directly comparable; wall-clock alignment is meaningless
    // (session 158). Reference side: tools/ref_units.py.
    void dumpUnitBoundary(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, int mode, bool exiting)
    {
        static const char *const spec = std::getenv("TOL_DUMP_UNITS");
        if (spec == nullptr || mode < 1 || mode > 9)
        {
            return;
        }
        static bool parsed = false;
        static uint32_t addr = 0u, len = 0u;
        static char dir[480] = {};
        if (!parsed)
        {
            parsed = true;
            const char *c1 = std::strchr(spec, ',');
            const char *c2 = c1 != nullptr ? std::strchr(c1 + 1, ',') : nullptr;
            if (c1 == nullptr || c2 == nullptr)
            {
                return;
            }
            addr = static_cast<uint32_t>(std::strtoul(spec, nullptr, 0));
            len = static_cast<uint32_t>(std::strtoul(c1 + 1, nullptr, 0));
            std::snprintf(dir, sizeof(dir), "%s", c2 + 1);
            if (len == 0u || addr >= PS2_RAM_SIZE || len > PS2_RAM_SIZE - addr)
            {
                len = 0u;
            }
        }
        if (len == 0u)
        {
            return;
        }
        char path[640];
        std::snprintf(path, sizeof(path), "%s\\port_unit%d%s.bin", dir, mode, exiting ? "_ret" : "");
        std::FILE *fp = std::fopen(path, "wb");
        if (fp == nullptr)
        {
            std::fprintf(stderr, "[ramdump] cannot open %s\n", path);
            return;
        }
        std::vector<uint8_t> bytes(len);
        for (uint32_t i = 0u; i < len; ++i)
            bytes[i] = runtime->Load8(rdram, ctx, (addr + i) & 0x01FFFFFFu);
        std::fwrite(bytes.data(), 1u, bytes.size(), fp);
        std::fclose(fp);
        std::fprintf(stderr, "[ramdump] unit%d%s 0x%08X..0x%08X -> %s\n", mode, exiting ? " ret" : "", addr,
                     addr + len, path);
    }

    // TOL_DUMP_RAM="addr,len,C:\path\dump_%u.bin[,intervalMs]": periodic guest-RAM snapshots, so the port's heap
    // can be diffed against the reference emulator's at the same milestone instead of compared field by field.
    void dumpRamIfDue(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const char *const spec = std::getenv("TOL_DUMP_RAM");
        if (spec == nullptr)
        {
            return;
        }
        static bool parsed = false;
        static uint32_t addr = 0u, len = 0u, intervalMs = 30000u, index = 0u;
        static char pathTemplate[512] = {};
        static uint64_t last = 0u;
        if (!parsed)
        {
            parsed = true;
            const char *c1 = std::strchr(spec, ',');
            const char *c2 = c1 != nullptr ? std::strchr(c1 + 1, ',') : nullptr;
            if (c1 == nullptr || c2 == nullptr)
            {
                std::fprintf(stderr, "[ramdump] bad TOL_DUMP_RAM (want addr,len,path[,ms])\n");
                return;
            }
            addr = static_cast<uint32_t>(std::strtoul(spec, nullptr, 0));
            len = static_cast<uint32_t>(std::strtoul(c1 + 1, nullptr, 0));
            const char *p = c2 + 1;
            const char *c3 = std::strrchr(p, ',');
            if (c3 != nullptr)
            {
                intervalMs = static_cast<uint32_t>(std::strtoul(c3 + 1, nullptr, 0));
                std::snprintf(pathTemplate, sizeof(pathTemplate), "%.*s", static_cast<int>(c3 - p), p);
            }
            else
            {
                std::snprintf(pathTemplate, sizeof(pathTemplate), "%s", p);
            }
        }
        const uint64_t now = GetTickCount64();
        if (last != 0u && now - last < intervalMs)
        {
            return;
        }
        last = now;
        char path[640];
        std::snprintf(path, sizeof(path), pathTemplate, index++);
        if (std::FILE *fp = std::fopen(path, "wb"))
        {
            std::vector<uint8_t> bytes(len);
            for (uint32_t i = 0u; i < len; ++i)
                bytes[i] = runtime->Load8(rdram, ctx, (addr + i) & 0x01FFFFFFu);
            std::fwrite(bytes.data(), 1u, bytes.size(), fp);
            std::fclose(fp);
            std::fprintf(stderr, "[ramdump] 0x%08X..0x%08X -> %s\n", addr, addr + len, path);
        }
    }

    void orderDispAProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        orderEvent("dispA", ctx);
        dumpRamIfDue(rdram, ctx, runtime);
        // 0x152200 is the switch-in: it reads the selector triple (0x3DB1A0 * 0x3DB1B0 + 0x3DB1C0) to pick the
        // context slot, then calls TCB+0x1B4. Logging the triple and the chosen TCB names the dispatch choice,
        // and shows whether the loader thread (TCB 0x4079A0, parked at 0x3661DC) is ever selected.
        static const bool sSelEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sSel = 0u;
        ++sSel;
        const uint32_t a = runtime->Load32(rdram, ctx, 0x003DB1A0u);
        const uint32_t b = runtime->Load32(rdram, ctx, 0x003DB1B0u);
        const uint32_t c = runtime->Load32(rdram, ctx, 0x003DB1C0u);
        const uint32_t slot = a * b + 0x0048F590u + c;
        const uint32_t tcb = (slot + 4u < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, slot) : 0u;
        const bool ok = (tcb >= 0x00100000u && tcb + 0x210u < PS2_RAM_SIZE);
        // Candidate test for the starvation: which TCB actually receives the scheduler turns? A tally per TCB
        // distinguishes "the GS workers monopolise turns" from "the prio-4 queue is not rotated".
        static std::map<uint32_t, uint32_t> sPickCount;
        ++sPickCount[tcb];
        // Loader TCB sample: +0x1AC alive, +0x1F0 state, +0x1B4 resume pc, +0x1A8 saved ra, plus how many times the
        // loader step and the fade have run. This is what says whether the thread survives the fade's return.
        if (sSelEnv && (sSel % 20u) == 0u)
        {
            const uint32_t loader = 0x004079A0u;
            std::fprintf(stderr,
                         "[tcb4] sel=%u alive=%u state=%u pc=0x%08X savedRa=0x%08X loaderSteps=%llu fades=%llu\n",
                         sSel, static_cast<unsigned>(runtime->Load8(rdram, ctx, loader + 0x1ACu)),
                         static_cast<unsigned>(runtime->Load8(rdram, ctx, loader + 0x1F0u)),
                         runtime->Load32(rdram, ctx, loader + 0x1B4u),
                         runtime->Load32(rdram, ctx, loader + 0x1A8u),
                         static_cast<unsigned long long>(gLoaderStepCalls),
                         static_cast<unsigned long long>(gFadeCalls));
        }
        if (sSelEnv && (sSel % 200u) == 0u)
        {
            // Fade curve: loader object 0x63D890 -> overlay object at +0x20 -> alpha (float) at +0x5C.
            float alpha = -1.0f;
            const uint32_t loaderObj = 0x0063D890u;
            const uint32_t overlay = runtime->Load32(rdram, ctx, loaderObj + 0x20u);
            if (overlay >= 0x00100000u && overlay + 0x60u < PS2_RAM_SIZE)
            {
                const uint32_t bits = runtime->Load32(rdram, ctx, overlay + 0x5Cu);
                std::memcpy(&alpha, &bits, sizeof(alpha));
            }
            std::fprintf(stderr, "[picks] after %u switch-ins: overlay=0x%08X alpha=%.3f", sSel, overlay, alpha);
            for (const auto &entry : sPickCount)
                std::fprintf(stderr, " 0x%08X=%u", entry.first, entry.second);
            std::fprintf(stderr, "\n");
        }
        if (sSelEnv && (sSel <= 10u || (sSel % 100u) == 0u))
        {
            std::fprintf(stderr,
                         "[select] #%u a=%u b=%u c=%u tcb=0x%08X pc(+1B4)=0x%08X alive(+1AC)=%u state(+1F0)=%u\n",
                         sSel, a, b, c, tcb, ok ? runtime->Load32(rdram, ctx, tcb + 0x1B4u) : 0u,
                         ok ? static_cast<unsigned>(runtime->Load8(rdram, ctx, tcb + 0x1ACu)) : 0u,
                         ok ? static_cast<unsigned>(runtime->Load8(rdram, ctx, tcb + 0x1F0u)) : 0u);
            // One-shot comparison: a TCB the dispatcher DOES pick (0x407580) versus the loader TCB it never
            // picks (0x4079A0). Priority is at +0x1F1, queue links at +0x1F8/+0x1FC/+0x200.
            if ((sSel % 200u) == 100u)
            {
                for (uint32_t slot = 2u; slot <= 4u; ++slot)
                {
                    const uint32_t t = 0x00407160u + slot * 0x210u;
                    std::fprintf(stderr,
                                 "[select]   tcb%d=0x%08X state=%u prio=%u started=%u next=0x%08X prev=0x%08X "
                                 "self=0x%08X pc(+1B4)=0x%08X\n",
                                 slot, t, static_cast<unsigned>(runtime->Load8(rdram, ctx, t + 0x1F0u)),
                                 static_cast<unsigned>(runtime->Load8(rdram, ctx, t + 0x1F1u)),
                                 static_cast<unsigned>(runtime->Load8(rdram, ctx, t + 0x1F3u)),
                                 runtime->Load32(rdram, ctx, t + 0x1F8u),
                                 runtime->Load32(rdram, ctx, t + 0x1FCu),
                                 runtime->Load32(rdram, ctx, t + 0x200u),
                                 runtime->Load32(rdram, ctx, t + 0x1B4u));
                }
            }
        }
        if (gOrdDispAPrev != nullptr)
        {
            gOrdDispAPrev(rdram, ctx, runtime);
        }
    }

    void orderDispBProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        orderEvent("dispB", ctx);
        if (gOrdDispBPrev != nullptr)
        {
            gOrdDispBPrev(rdram, ctx, runtime);
        }
    }

    PS2Runtime::RecompiledFunction gOrdYieldPrev = nullptr;
    PS2Runtime::RecompiledFunction gOrdParkPrev = nullptr;

    // One task node: vtable, +4 (the successor the parent acquires) and +8 (the "busy" byte read by
    // vtable[0x0C] = 0x205F80). The tree is walked because the app only advances when a descendant produces
    // a successor, so the first node that is idle with no successor is the leaf that fails to report.
    void printTreeNode(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, const char *label, uint32_t node)
    {
        const bool ok = (node >= 0x00100000u && node + 0x60u < PS2_RAM_SIZE);
        std::fprintf(stderr,
                     "[tree] %s node=0x%08X vtbl=0x%08X +4=0x%08X busy(+8)=%u state(+38)=%d b4D=%u b4E=%u\n", label,
                     node, ok ? runtime->Load32(rdram, ctx, node) : 0u,
                     ok ? runtime->Load32(rdram, ctx, node + 4u) : 0u,
                     ok ? static_cast<unsigned>(runtime->Load8(rdram, ctx, node + 8u)) : 0u,
                     ok ? static_cast<int>(runtime->Load32(rdram, ctx, node + 0x38u)) : -1,
                     ok ? static_cast<unsigned>(runtime->Load8(rdram, ctx, node + 0x4Du)) : 0u,
                     ok ? static_cast<unsigned>(runtime->Load8(rdram, ctx, node + 0x4Eu)) : 0u);
    }

    // THE resume test.
    //
    // The parked app-job thread waits at 0x3661DC, and the loop body does not spin on the wait byte - it calls
    // the scheduler:   0x3661CC jalr $t9    /    0x3661D4 jal func_15231C   (ra := 0x3661DC)
    // 0x15231C belongs to the same 0x152xxx family as service A (0x152200), service B (0x15253C) and the loop
    // top (0x15243C), i.e. the wait is a cooperative yield into the pump.
    //
    // So: if 0x15231C is entered once (ra=0x3661DC) and never again, the guest thread is never re-dispatched and
    // the port's yield/resume layer is the bug. If it is entered repeatedly, the thread is being resumed and the
    // failure is further in (stale &this+0x80 payload). "park" counts entries into FUN_00366090 for the same
    // reason, from the other end.
    void fadeYieldSample(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx);

    void orderYieldProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // The [fadeyield] card-fade sampler must ride the *effective* 0x15231C wrapper: this probe is
        // installed after yieldTraceProbe and silently replaces it, so a sampler that is only called from
        // there never runs (the "two replaceFunction installs" trap).
        fadeYieldSample(runtime, rdram, ctx);
        // Deliberately NOT routed through orderEvent's tag-based suppression: this probe exists to prove whether
        // the call happens at all, and a filtered probe cannot distinguish "never called" from "suppressed".
        const uint32_t curBefore = runtime->Load32(rdram, ctx, 0x003DB198u);
        const bool curOk = (curBefore >= 0x00407160u && curBefore + 0x210u <= 0x00407E00u);
        const unsigned aliveBefore = curOk ? static_cast<unsigned>(runtime->Load8(rdram, ctx, curBefore + 0x1ACu)) : 0u;
        static uint32_t sYields = 0u;
        ++sYields;
        if (sYields <= 30u)
        {
            std::fprintf(stderr, "[yield] #%u enter ra=0x%08X cur=0x%08X alive_before=%u\n", sYields, GPR_U32(ctx, 31),
                         curBefore, aliveBefore);
        }
        orderEvent("yield", ctx);
        // Captured before the callee runs: the real 0x15231C row rewrites $ra, so a post-call check would never
        // match the caller, and $s1 is the app object only at the call site.
        const uint32_t raIn = GPR_U32(ctx, 31);
        const uint32_t objIn = GPR_U32(ctx, 17);
        if (gOrdYieldPrev != nullptr)
        {
            gOrdYieldPrev(rdram, ctx, runtime);
        }
        // Session 152: the app job's run loop yields from 0x3661D4 with $s1 holding the app object, and the loop
        // condition is `obj->vtable[0x0C]()` = `lbu v0,8(obj)` (vtable 0x3DA320 + 0x0C -> 0x205F80). FUN_00365630
        // is the step that advances the object: +0x70 outer state, +0x72 next/inner state, +0x74 phase, and it
        // reads the job table through FUN_002E0820(0, ...). Dumping those fields at the park says exactly which
        // state the loader is stuck in, instead of inferring it from the call graph.
        if (raIn == 0x003661DCu)
        {
            static uint32_t sPark = 0u;
            ++sPark;
            static const bool sDumpEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
            if (sDumpEnv && (sPark <= 6u || (sPark % 5u) == 0u))
            {
                const uint32_t obj = objIn;   // $s1 - the app object
                const bool ok = (obj >= 0x00100000u && obj + 0xA0u < PS2_RAM_SIZE);
                const uint32_t child = ok ? runtime->Load32(rdram, ctx, obj + 0x18u) : 0u;
                const bool childOk = (child >= 0x00100000u && child + 0x20u < PS2_RAM_SIZE);
                const uint32_t jt = 0x004E9140u;
                // Cadence without a clock: the host already maintains these atomics, so the ratio between
                // app-loop iterations, run-loop turns and guest entries answers "is the EE throttled, or is this
                // thread waiting?" without any chrono (the chrono attempt returned garbage).
                const unsigned long long enter = g_eeEnterGuestCount.load(std::memory_order_relaxed);
                const unsigned long long loops = g_eeRunLoopIterations.load(std::memory_order_relaxed);
                const unsigned long long events = g_eeProcessPendingEventsCount.load(std::memory_order_relaxed);
                const unsigned long long xfers = g_tolGuestTransfers;
                std::fprintf(stderr,
                             "[appobj] #%u enter=%llu loops=%llu events=%llu xfer=%llu obj=0x%08X +4=%u busy(+8)=%u "
                             "outer(+70)=%u next(+72)=0x%04X phase(+74)=%d "
                             "cur(+14)=%d cnt(+64)=%d res(+80)=0x%08X child=0x%08X ch4=%u ch8=%u "
                             "jt0=[0x%08X pay=0x%04X]\n",
                             sPark, enter, loops, events, xfers, obj, ok ? runtime->Load32(rdram, ctx, obj + 4u) : 0u,
                             ok ? static_cast<unsigned>(runtime->Load8(rdram, ctx, obj + 8u)) : 0u,
                             ok ? static_cast<unsigned>(runtime->Load16(rdram, ctx, obj + 0x70u)) : 0u,
                             ok ? static_cast<unsigned>(runtime->Load16(rdram, ctx, obj + 0x72u)) : 0u,
                             ok ? static_cast<int>(runtime->Load32(rdram, ctx, obj + 0x74u)) : 0,
                             ok ? static_cast<int>(runtime->Load32(rdram, ctx, obj + 0x14u)) : -1,
                             ok ? static_cast<int>(runtime->Load32(rdram, ctx, obj + 0x64u)) : -1,
                             ok ? runtime->Load32(rdram, ctx, obj + 0x80u) : 0u, child,
                             childOk ? runtime->Load32(rdram, ctx, child + 4u) : 0u,
                             childOk ? static_cast<unsigned>(runtime->Load8(rdram, ctx, child + 8u)) : 0u,
                             runtime->Load32(rdram, ctx, jt),
                             static_cast<unsigned>(runtime->Load16(rdram, ctx, jt + 6u)));
                // Walk the tree: level 0's list is obj+0x18 (count obj+0x64, vtable obj+0x10); every deeper level
                // uses the embedded sub-object at +0x50 and its list at +0x58 with count 1 (see 0x305898: a1=s0+0x58,
                // a2=1). Only the first child of each deeper level is followed.
                if (ok)
                {
                    const uint32_t count0 = runtime->Load32(rdram, ctx, obj + 0x64u);
                    const uint32_t shown = (count0 < 4u) ? count0 : 4u;
                    for (uint32_t i = 0u; i < shown; ++i)
                    {
                        const uint32_t l1 = runtime->Load32(rdram, ctx, obj + 0x18u + i * 4u);
                        printTreeNode(runtime, rdram, ctx, "L1", l1);
                        uint32_t deeper = l1;
                        for (uint32_t depth = 2u; depth <= 4u; ++depth)
                        {
                            if (deeper < 0x00100000u || deeper + 0x60u >= PS2_RAM_SIZE)
                            {
                                break;
                            }
                            const uint32_t next = runtime->Load32(rdram, ctx, deeper + 0x58u);
                            if (next < 0x00100000u || next == deeper)
                            {
                                break;
                            }
                            char label[8];
                            std::snprintf(label, sizeof(label), "L%u", depth);
                            printTreeNode(runtime, rdram, ctx, label, next);
                            deeper = next;
                        }
                    }
                }
            }
        }
        if (sYields <= 30u)
        {
            const uint32_t curAfter = runtime->Load32(rdram, ctx, 0x003DB198u);
            const bool ok2 = (curAfter >= 0x00407160u && curAfter + 0x210u <= 0x00407E00u);
            const unsigned aliveAfter =
                ok2 ? static_cast<unsigned>(runtime->Load8(rdram, ctx, curAfter + 0x1ACu)) : 0u;
            std::fprintf(stderr, "[yield] #%u exit  cur=0x%08X alive_after=%u v0=0x%08X\n", sYields, curAfter, aliveAfter,
                         GPR_U32(ctx, 2));
        }
    }

    void orderParkProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        orderEvent("park", ctx);
        if (gOrdParkPrev != nullptr)
        {
            gOrdParkPrev(rdram, ctx, runtime);
        }
    }

    PS2Runtime::RecompiledFunction gOrdChildStepPrev = nullptr;
    uint32_t gChildRetObj = 0u;

    // THE decisive measurement.
    //
    // FUN_00365700 does:
    //   0x365818  a0 = *(s0+0x18)          // child object (0x63E610)
    //   0x36581C  t9 = *(a0)               // child vtable (0x3D7630)
    //   0x365820  t9 = *(t9+0x10)          // -> 0x003059B0
    //   0x365824  jalr $t9  (a1 = *(s0+4)) // child step
    //   0x36582C  bnel $v0,$zero,0x365B9C  // nonzero = success, skip the claim
    //   0x365834  a0 = 0 ; 0x365838 jal 0x2E1F80   // v0 == 0 -> CLAIM slot 0
    //
    // So the claim is the "the step returned 0" branch. If this probe reports ret=0, the claim is a symptom
    // and the defect is inside FUN_003059B0, not in dispatch order or the job table.
    void orderChildStepProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t a0 = GPR_U32(ctx, 4);
        const uint32_t a1 = GPR_U32(ctx, 5);
        if (gOrdChildStepPrev != nullptr)
        {
            gOrdChildStepPrev(rdram, ctx, runtime);
        }
        if (gChildRetObj == 0u)
        {
            gChildRetObj = GPR_U32(ctx, 2);   // the object the child step hands back (0x63EB00 when it succeeds)
        }
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        if (!sEnv)
        {
            return;
        }
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 20u || (sCalls % 200u) == 0u)
        {
            std::fprintf(stderr, "[childstep] #%u child=0x%08X a1=0x%08X ret=0x%08X ra=0x%08X\n", sCalls, a0, a1,
                         GPR_U32(ctx, 2), GPR_U32(ctx, 31));
        }
    }

    PS2Runtime::RecompiledFunction gOrdRescPrev = nullptr;
    PS2Runtime::RecompiledFunction gOrdSubmPrev = nullptr;
    PS2Runtime::RecompiledFunction gOrdEnt0Prev = nullptr;
    PS2Runtime::RecompiledFunction gOrdClm2Prev = nullptr;

    // FUN_003211C0 (the reserver/orchestrator) - does it reach a release?
    //
    // Its complete direct call graph (grep of 0x3211c0) contains 0x2E1F80 (reserve, 0x321334),
    // 0x2E1EF0 (read, 0x3214B0) and 0x2E0880 (submit chain head, 0x3215B8) - and *no* 0x2E0A70,
    // 0x2E1040 or 0x2E15C0, which are the only callers of the release. So it cannot reach the release;
    // these probes measure how far it actually gets and which site drives the reserve/submit.
    void orderRescProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint8_t before = static_cast<uint8_t>(runtime->Load8(rdram, ctx, 0x004E9140u));
        orderEvent("resc", ctx);
        if (gOrdRescPrev != nullptr)
        {
            gOrdRescPrev(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        if (!sEnv)
        {
            return;
        }
        const uint8_t after = static_cast<uint8_t>(runtime->Load8(rdram, ctx, 0x004E9140u));
        std::fprintf(stderr, "[resc] status0 %02X -> %02X  bit1 %u -> %u  ret=0x%08X\n", static_cast<unsigned>(before),
                     static_cast<unsigned>(after), static_cast<unsigned>((before >> 1) & 1u),
                     static_cast<unsigned>((after >> 1) & 1u), GPR_U32(ctx, 2));
    }

    PS2Runtime::RecompiledFunction gOrdOrchPrev = nullptr;
    PS2Runtime::RecompiledFunction gLeafStepPrev = nullptr;
    PS2Runtime::RecompiledFunction gState4Prev = nullptr;
    PS2Runtime::RecompiledFunction gLoaderStepPrev = nullptr;
    PS2Runtime::RecompiledFunction gBusyAttachPrev = nullptr;
    PS2Runtime::RecompiledFunction gBusySetPrev = nullptr;
    PS2Runtime::RecompiledFunction gFadePrev = nullptr;
    PS2Runtime::RecompiledFunction gFadeWaitPrev = nullptr;
    PS2Runtime::RecompiledFunction gGsIsrPrev = nullptr;
    PS2Runtime::RecompiledFunction gQueueWalkPrev = nullptr;
    PS2Runtime::RecompiledFunction gQueueNextPrev = nullptr;
    PS2Runtime::RecompiledFunction gQueueMatchPrev = nullptr;

    // The spin: FUN_00349C00 is a queue walk
    //     FUN_003341a0(&it, 0,0,0, 2, type)
    //     while (FUN_003343e0(&it) == 0) { item = FUN_00334400(&it); v = FUN_003344e0(item);
    //                                      switch (type) { ... thunk_FUN_00334530(item) ... }
    //                                      FUN_003341e0(&it, ...); }
    // Counting the walk entry, every item yielded (0x3343E0) and every predicate match (0x334530) shows whether
    // the queue is permanently non-empty while nothing ever matches.
    uint64_t gQueueCalls = 0u;
    uint64_t gQueueYields = 0u;
    uint64_t gQueueMatches = 0u;
    uint32_t gQueueLastType = 0xFFFFFFFFu;

    void queueWalkProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t type = GPR_U32(ctx, 4);
        static const bool sEnv = std::getenv("TOL_TRACE_QUEUE") != nullptr;
        ++gQueueCalls;
        gQueueLastType = type;
        if (sEnv && (gQueueCalls <= 8u || (gQueueCalls % 200u) == 0u))
            std::fprintf(stderr, "[queue] walk #%llu type=%u a1=0x%08X a2=0x%08X (yields=%llu matches=%llu)\n",
                         static_cast<unsigned long long>(gQueueCalls), type, GPR_U32(ctx, 5), GPR_U32(ctx, 6),
                         static_cast<unsigned long long>(gQueueYields),
                         static_cast<unsigned long long>(gQueueMatches));
        if (gQueueWalkPrev != nullptr)
        {
            gQueueWalkPrev(rdram, ctx, runtime);
        }
    }

    void queueNextProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gQueueNextPrev != nullptr)
        {
            gQueueNextPrev(rdram, ctx, runtime);
        }
        ++gQueueYields;
        static const bool sEnv = std::getenv("TOL_TRACE_QUEUE") != nullptr;
        if (sEnv && (gQueueYields % 500u) == 0u)
        {
            // The 233-slot resource table behind *(0x3DB660): slot i's type is (*(u8*)(i*0x18 + base + 0x24) & 0xF)
            // per FUN_003344A0. A histogram says whether the guest registered anything and which types exist.
            const uint32_t base = runtime->Load32(rdram, ctx, 0x003DB660u);
            uint32_t hist[16] = {};
            uint32_t active = 0u;
            if (base >= 0x00100000u && base + 0xE9u * 0x18u < PS2_RAM_SIZE)
            {
                for (uint32_t i = 0u; i <= 0xE8u; ++i)
                {
                    const uint8_t type = static_cast<uint8_t>(runtime->Load8(rdram, ctx, base + i * 0x18u + 0x24u)) & 0x0Fu;
                    ++hist[type];
                    if (type != 0u && type != 6u)
                        ++active;
                }
            }
            std::fprintf(stderr,
                         "[queue] yields=%llu ret=0x%08X matches=%llu type=%u walks=%llu table=0x%08X active=%u "
                         "hist=",
                         static_cast<unsigned long long>(gQueueYields), GPR_U32(ctx, 2),
                         static_cast<unsigned long long>(gQueueMatches), gQueueLastType,
                         static_cast<unsigned long long>(gQueueCalls), base, active);
            for (uint32_t i = 0u; i < 16u; ++i)
                if (hist[i] != 0u)
                    std::fprintf(stderr, " t%u=%u", i, hist[i]);
            // The walk's own filter: type nibble (+0x24) == 2 and the byte at +0x25 == the queried code.
            // Histogram +0x25 for the type-2 entries to see which states they actually hold.
            if (base >= 0x00100000u && base + 0xE9u * 0x18u < PS2_RAM_SIZE)
            {
                uint32_t stateHist[256] = {};
                for (uint32_t i = 0u; i <= 0xE8u; ++i)
                {
                    const uint8_t type = static_cast<uint8_t>(runtime->Load8(rdram, ctx, base + i * 0x18u + 0x24u)) & 0x0Fu;
                    if (type != 2u)
                        continue;
                    const uint8_t state = static_cast<uint8_t>(runtime->Load8(rdram, ctx, base + i * 0x18u + 0x25u));
                    ++stateHist[state];
                }
                std::fprintf(stderr, "[queue]   type2 states:");
                for (uint32_t i = 0u; i < 256u; ++i)
                    if (stateHist[i] != 0u)
                        std::fprintf(stderr, " s%u=%u", i, stateHist[i]);
                std::fprintf(stderr, "\n");
            }
            // The walk's `a2` comes from FUN_0027B870(1, idx):
            //     *(u8*)(iGpffff87bc * 0x12D8 + 0x4A86D9)
            // where iGpffff87bc is the int at gp-0x7844. Bits 1/3/5 of that byte gate processing for
            // types 16/17/18. Sample it (and detect changes) rather than assuming the scaled index is zero.
            {
                const uint32_t gp = GPR_U32(ctx, 28);
                const uint32_t indexAddr = gp - 0x7844u;
                if (gp >= 0x00100000u && indexAddr + 4u < PS2_RAM_SIZE)
                {
                    const uint32_t index = runtime->Load32(rdram, ctx, indexAddr);
                    const uint32_t modeAddr = index * 0x12D8u + 0x4A86D9u;
                    if (modeAddr + 4u < PS2_RAM_SIZE && index < 0x1000u)
                    {
                        const uint32_t mode = runtime->Load8(rdram, ctx, modeAddr);
                        static uint32_t sLastMode = 0xFFFFFFFFu;
                        static uint32_t sChanges = 0u;
                        const bool changed = (mode != sLastMode);
                        if (changed)
                        {
                            ++sChanges;
                            sLastMode = mode;
                        }
                        std::fprintf(stderr,
                                     "[queue]   mode byte idx=0x%08X addr=0x%08X val=0x%02X changes=%u "
                                     "which1=[%u,%u,%u]\n",
                                     index, modeAddr, mode & 0xFFu, sChanges, (mode >> 1) & 1u, (mode >> 3) & 1u,
                                     (mode >> 5) & 1u);
                    }
                }
            }
        }
    }

    void queueMatchProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gQueueMatchPrev != nullptr)
        {
            gQueueMatchPrev(rdram, ctx, runtime);
        }
        ++gQueueMatches;
    }

    // ---- Sprite VU0 macro register loader (0x15CB70) -----------------------------------------------
    // ctx+0x1248 holds 0x15CB70, called by the sprite flush FUN_0015c2a0 immediately before the vertex
    // transform at 0x15CCB0. It is `ctc2 $zero,$vi1` followed by eleven `vlqi.xyzw vf1..vf11,(vi1++)`:
    // a macro-mode load of the sprite transform matrix and scale/offset vectors from VU0 DATA memory.
    //
    // The corpus emits macro-mode `vlqi` as READ128((vi1 & 0x3FF) << 4), i.e. an EE address, but the
    // instruction loads from VU0 data memory (0x11004000, PS2Memory::getVU0Data()). Measured effect of the
    // wrong source: the transform at 0x15CCB0 receives an all-zero matrix, every vertex comes out as the
    // clamp value (bank X = 0x7FF8, Y/Z/colour 0) and the whole sprite is culled. This override performs
    // the load the hardware performs.
    void spriteVu0Load11(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->vi[1] = 0u;
        ctx->pc = GPR_U32(ctx, 31);
        const uint8_t *mem = runtime->memory().getVU0Data();
        if (mem == nullptr)
        {
            return;
        }
        for (int i = 1; i <= 11; ++i)
        {
            const uint32_t addr = ((uint32_t)ctx->vi[1] & 0x3FFu) << 4;
            std::memcpy(&ctx->vu0_vf[i], mem + addr, 16u);
            ctx->vi[1] = static_cast<uint16_t>(ctx->vi[1] + 1u);
        }
        if (std::getenv("TOL_TRACE_VU0MEM") != nullptr)
        {
            static bool sDumped = false;
            if (!sDumped)
            {
                sDumped = true;
                std::fprintf(stderr, "[vu0mem] first 12 qwords of VU0 data memory:");
                for (uint32_t q = 0u; q < 12u; ++q)
                {
                    uint64_t lo = 0u, hi = 0u;
                    std::memcpy(&lo, mem + q * 16u, 8u);
                    std::memcpy(&hi, mem + q * 16u + 8u, 8u);
                    std::fprintf(stderr, " [%02u]=%016llX%016llX", q,
                                 static_cast<unsigned long long>(hi),
                                 static_cast<unsigned long long>(lo));
                }
                std::fprintf(stderr, "\n");
            }
        }
    }

    // 0x15C740 / 0x15C760 / 0x15BF60 are the other macro-mode `vlqi`/`vsqi` users in the sprite path.
    // The corpus emits those opcodes as READ128/WRITE128 at (vi & 0x3FF) << 4, i.e. an EE address, but the
    // hardware address is VU0 data memory (0x11004000 = PS2Memory::getVU0Data(), 256 qwords). The funnelled
    // effect: FUN_001EC150 multiplies VF9's slot by the live entity scale/opacity through FUN_0015C740/
    // FUN_0015C760 and FUN_0015BF60 composes the entity matrix through 0x1B/0x00, but every one of those
    // writes lands in low EE RAM instead of VU0 memory. The transform at 0x15CCB0 therefore keeps using the
    // VU0 data-memory seed captured at one reference flush: a frozen matrix and opacity (the startup card's
    // stale position and alpha 0x20). These three overrides perform the hardware access.
    //
    //   FUN_0015C740(a1 = index, a2 = src)  : VU0[qword a1] = *(vec128*)src
    //   FUN_0015C760(a1 = index, a2 = dst)  : *(vec128*)dst = VU0[qword a1]
    //   FUN_0015BF60(a1 = matrix ptr)       : compose the entity matrix with the pending clip vectors
    //
    // TOL_VU0_LOCAL=0 disables them for an A/B run.
    constexpr uint32_t kVu0DataBytes = 4096u; // 0x11004000 .. 0x11004FFF

    uint32_t vu0DataByteOffset(uint32_t index)
    {
        return (index & 0xFFu) * 16u; // VU0 data memory is 256 qwords; hardware wraps at 8 bits
    }

    void spriteVu0WriteIndexed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint8_t *mem = runtime->memory().getVU0Data();
        const uint32_t offset = vu0DataByteOffset(GPR_U32(ctx, 5));
        const uint32_t source = GPR_U32(ctx, 6);
        if (mem != nullptr && offset + 16u <= kVu0DataBytes)
        {
            const __m128i value = runtime->Load128(rdram, ctx, source);
            std::memcpy(mem + offset, &value, 16u);
        }
        ctx->pc = GPR_U32(ctx, 31);
    }

    void spriteVu0ReadIndexed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint8_t *mem = runtime->memory().getVU0Data();
        const uint32_t offset = vu0DataByteOffset(GPR_U32(ctx, 5));
        const uint32_t destination = GPR_U32(ctx, 6);
        if (mem != nullptr && offset + 16u <= kVu0DataBytes)
        {
            __m128i value{};
            std::memcpy(&value, mem + offset, 16u);
            runtime->Store128(rdram, ctx, destination, value);
        }
        ctx->pc = GPR_U32(ctx, 31);
    }

    void spriteVu0Matrix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint8_t *mem = runtime->memory().getVU0Data();
        if (mem == nullptr)
        {
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        const uint32_t matrixAddress = GPR_U32(ctx, 5);
        const __m128 m1 = _mm_castsi128_ps(runtime->Load128(rdram, ctx, matrixAddress + 0x00u));
        const __m128 m2 = _mm_castsi128_ps(runtime->Load128(rdram, ctx, matrixAddress + 0x10u));
        const __m128 m3 = _mm_castsi128_ps(runtime->Load128(rdram, ctx, matrixAddress + 0x20u));
        const __m128 m4 = _mm_castsi128_ps(runtime->Load128(rdram, ctx, matrixAddress + 0x30u));
        // vlqi vf5..vf8, vi1 (vi1 = 0x1B) - the pending clip vectors, read before the matrix is stored.
        __m128 v5{}, v6{}, v7{}, v8{};
        std::memcpy(&v5, mem + vu0DataByteOffset(0x1Bu) + 0x00u, 16u);
        std::memcpy(&v6, mem + vu0DataByteOffset(0x1Cu) + 0x00u, 16u);
        std::memcpy(&v7, mem + vu0DataByteOffset(0x1Du) + 0x00u, 16u);
        std::memcpy(&v8, mem + vu0DataByteOffset(0x1Eu) + 0x00u, 16u);
        // vsqi vf1..vf4, (vi1++) - vi1 advanced past the four loads (0x1B..0x1E), so these go to 0x1F..0x22.
        std::memcpy(mem + vu0DataByteOffset(0x1Fu) + 0x00u, &m1, 16u);
        std::memcpy(mem + vu0DataByteOffset(0x20u) + 0x00u, &m2, 16u);
        std::memcpy(mem + vu0DataByteOffset(0x21u) + 0x00u, &m3, 16u);
        std::memcpy(mem + vu0DataByteOffset(0x22u) + 0x00u, &m4, 16u);
        // vf10..vf13 = vf5*m.x + vf6*m.y + vf7*m.z + vf8*m.w for each matrix column; stored at 0x00..0x03.
        const auto transform = [](const __m128 &a, const __m128 &b, const __m128 &c, const __m128 &d,
                                  const __m128 &column) {
            __m128 acc = _mm_mul_ps(a, _mm_shuffle_ps(column, column, _MM_SHUFFLE(0, 0, 0, 0)));
            acc = _mm_add_ps(acc, _mm_mul_ps(b, _mm_shuffle_ps(column, column, _MM_SHUFFLE(1, 1, 1, 1))));
            acc = _mm_add_ps(acc, _mm_mul_ps(c, _mm_shuffle_ps(column, column, _MM_SHUFFLE(2, 2, 2, 2))));
            return _mm_add_ps(acc, _mm_mul_ps(d, _mm_shuffle_ps(column, column, _MM_SHUFFLE(3, 3, 3, 3))));
        };
        const __m128 r1 = transform(v5, v6, v7, v8, m1);
        const __m128 r2 = transform(v5, v6, v7, v8, m2);
        const __m128 r3 = transform(v5, v6, v7, v8, m3);
        const __m128 r4 = transform(v5, v6, v7, v8, m4);
        std::memcpy(mem + vu0DataByteOffset(0x00u), &r1, 16u);
        std::memcpy(mem + vu0DataByteOffset(0x01u), &r2, 16u);
        std::memcpy(mem + vu0DataByteOffset(0x02u), &r3, 16u);
        std::memcpy(mem + vu0DataByteOffset(0x03u), &r4, 16u);
        ctx->pc = GPR_U32(ctx, 31);
    }

    void vu0MatrixCompose(const uint8_t *mem, uint8_t *memWrite,
                          const uint32_t *aBase, const uint32_t *bBase, uint32_t outBase)
    {
        __m128 a[4], b[4];
        for (int i = 0; i < 4; ++i)
        {
            std::memcpy(&a[i], mem + vu0DataByteOffset(aBase[i]) + 0x00u, 16u);
            std::memcpy(&b[i], mem + vu0DataByteOffset(bBase[i]) + 0x00u, 16u);
        }
        for (int j = 0; j < 4; ++j)
        {
            // vf10..vf13 = vf5*vf1[x/y/z/w] + vf6*... + vf7*... + vf8*... for each column.
            __m128 acc = _mm_mul_ps(a[0], _mm_shuffle_ps(b[j], b[j], _MM_SHUFFLE(0, 0, 0, 0)));
            acc = _mm_add_ps(acc, _mm_mul_ps(a[1], _mm_shuffle_ps(b[j], b[j], _MM_SHUFFLE(1, 1, 1, 1))));
            acc = _mm_add_ps(acc, _mm_mul_ps(a[2], _mm_shuffle_ps(b[j], b[j], _MM_SHUFFLE(2, 2, 2, 2))));
            acc = _mm_add_ps(acc, _mm_mul_ps(a[3], _mm_shuffle_ps(b[j], b[j], _MM_SHUFFLE(3, 3, 3, 3))));
            std::memcpy(memWrite + vu0DataByteOffset(outBase + j) + 0x00u, &acc, 16u);
        }
    }

    // 0x15C780: copy four qwords from a pointer into VU0 data memory at qword index a1.
    void spriteVu0WriteBlock4(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint8_t *mem = runtime->memory().getVU0Data();
        const uint32_t index = GPR_U32(ctx, 5) & 0x3FFu;
        const uint32_t src = GPR_U32(ctx, 6);
        if (mem != nullptr)
        {
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                const __m128i value = runtime->Load128(rdram, ctx, src + i * 16u);
                const uint32_t off = vu0DataByteOffset(index + i);
                if (off + 16u <= kVu0DataBytes)
                    std::memcpy(mem + off, &value, 16u);
            }
            ctx->vi[1] = static_cast<uint16_t>((index + 4u) & 0x3FFu);
        }
        ctx->pc = GPR_U32(ctx, 31);
    }

    // 0x15C7B0: read four qwords from VU0 data memory at qword index a1 into a pointer.
    void spriteVu0ReadBlock4(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint8_t *mem = runtime->memory().getVU0Data();
        const uint32_t index = GPR_U32(ctx, 5) & 0x3FFu;
        const uint32_t dst = GPR_U32(ctx, 6);
        if (mem != nullptr)
        {
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                __m128i value{};
                const uint32_t off = vu0DataByteOffset(index + i);
                if (off + 16u <= kVu0DataBytes)
                    std::memcpy(&value, mem + off, 16u);
                runtime->Store128(rdram, ctx, dst + i * 16u, value);
            }
            ctx->vi[1] = static_cast<uint16_t>((index + 4u) & 0x3FFu);
        }
        ctx->pc = GPR_U32(ctx, 31);
    }

    // 0x15BEE0: q27..q30 = q19..q22 * q23..q26 (pending clip vectors for the 2D/sprite transform).
    void spriteVu0MatrixBEE0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        uint8_t *mem = runtime->memory().getVU0Data();
        if (mem != nullptr)
        {
            const uint32_t aBase[4] = {0x13u, 0x14u, 0x15u, 0x16u};
            const uint32_t bBase[4] = {0x17u, 0x18u, 0x19u, 0x1Au};
            vu0MatrixCompose(mem, mem, aBase, bBase, 0x1Bu);
            ctx->vi[1] = 0x1Fu;
        }
        ctx->pc = GPR_U32(ctx, 31);
    }

    // 0x15BFF0: read q43..q46 and pending q27..q30, store the matrix to q31..q34 and its product to q0..q3.
    void spriteVu0MatrixBFF0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        uint8_t *mem = runtime->memory().getVU0Data();
        if (mem != nullptr)
        {
            uint8_t matrix[4 * 16];
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                const uint32_t off = vu0DataByteOffset(0x2Bu + i);
                std::memcpy(matrix + i * 16u, mem + off, 16u);
                const uint32_t dst = vu0DataByteOffset(0x1Fu + i);
                std::memcpy(mem + dst, matrix + i * 16u, 16u);
            }
            const uint32_t aBase[4] = {0x1Bu, 0x1Cu, 0x1Du, 0x1Eu};
            const uint32_t bBase[4] = {0x1Fu, 0x20u, 0x21u, 0x22u};
            vu0MatrixCompose(mem, mem, aBase, bBase, 0x00u);
            ctx->vi[1] = 0x2Fu;
            ctx->vi[2] = 0x23u;
            ctx->vi[3] = 4u;
        }
        ctx->pc = GPR_U32(ctx, 31);
    }

    // 0x15C090: q9.xy = f12,f13; q10.xy = f14,f15 (viewport thresholds).
    void spriteVu0SetViewport(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        uint8_t *mem = runtime->memory().getVU0Data();
        if (mem != nullptr)
        {
            const uint32_t f12 = [&] { uint32_t b = 0u; std::memcpy(&b, &ctx->f[12], 4u); return b; }();
            const uint32_t f13 = [&] { uint32_t b = 0u; std::memcpy(&b, &ctx->f[13], 4u); return b; }();
            const uint32_t f14 = [&] { uint32_t b = 0u; std::memcpy(&b, &ctx->f[14], 4u); return b; }();
            const uint32_t f15 = [&] { uint32_t b = 0u; std::memcpy(&b, &ctx->f[15], 4u); return b; }();
            const uint32_t o9 = vu0DataByteOffset(9u);
            const uint32_t o10 = vu0DataByteOffset(10u);
            std::memcpy(mem + o9 + 0u, &f12, 4u);
            std::memcpy(mem + o9 + 4u, &f13, 4u);
            std::memcpy(mem + o10 + 0u, &f14, 4u);
            std::memcpy(mem + o10 + 4u, &f15, 4u);
            ctx->vi[1] = 11u;
        }
        ctx->pc = GPR_U32(ctx, 31);
    }

    // 0x15C6E0 / 0x15C700 / 0x15C720: store one float component (x/y/z) into qword index a1.
    void spriteVu0SetLane(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t lane)
    {
        (void)rdram;
        uint8_t *mem = runtime->memory().getVU0Data();
        const uint32_t index = GPR_U32(ctx, 5) & 0x3FFu;
        if (mem != nullptr)
        {
            uint32_t bits = 0u;
            std::memcpy(&bits, &ctx->f[12], 4u);
            const uint32_t off = vu0DataByteOffset(index) + lane * 4u;
            if (off + 4u <= kVu0DataBytes)
                std::memcpy(mem + off, &bits, 4u);
            ctx->vi[1] = static_cast<uint16_t>((index + 1u) & 0x3FFu);
        }
        ctx->pc = GPR_U32(ctx, 31);
    }
    void spriteVu0SetLaneX(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        spriteVu0SetLane(rdram, ctx, runtime, 0u);
    }
    void spriteVu0SetLaneY(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        spriteVu0SetLane(rdram, ctx, runtime, 1u);
    }
    void spriteVu0SetLaneZ(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        spriteVu0SetLane(rdram, ctx, runtime, 2u);
    }

    // 0x15C7F0: copy q35..q38 into q11..q14.
    void spriteVu0MoveBlock4(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        uint8_t *mem = runtime->memory().getVU0Data();
        if (mem != nullptr)
        {
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                const uint32_t src = vu0DataByteOffset(0x23u + i);
                const uint32_t dst = vu0DataByteOffset(0x0Bu + i);
                std::memcpy(mem + dst, mem + src, 16u);
            }
            ctx->vi[1] = 0x27u;
            ctx->vi[2] = 0x0Fu;
        }
        ctx->pc = GPR_U32(ctx, 31);
    }

    // 0x104510 / 0x104550: generic one-qword VU0 data write/read (index in a0/a1).
    void spriteVu0WriteOneQword(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint8_t *mem = runtime->memory().getVU0Data();
        const uint32_t index = GPR_U32(ctx, 4) & 0x3FFu;
        const uint32_t src = GPR_U32(ctx, 5);
        if (mem != nullptr)
        {
            const __m128i value = runtime->Load128(rdram, ctx, src);
            const uint32_t off = vu0DataByteOffset(index);
            if (off + 16u <= kVu0DataBytes)
                std::memcpy(mem + off, &value, 16u);
            ctx->vi[1] = static_cast<uint16_t>((index + 1u) & 0x3FFu);
        }
        ctx->pc = GPR_U32(ctx, 31);
    }
    void spriteVu0ReadOneQword(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint8_t *mem = runtime->memory().getVU0Data();
        const uint32_t dst = GPR_U32(ctx, 4);
        const uint32_t index = GPR_U32(ctx, 5) & 0x3FFu;
        if (mem != nullptr)
        {
            __m128i value{};
            const uint32_t off = vu0DataByteOffset(index);
            if (off + 16u <= kVu0DataBytes)
                std::memcpy(&value, mem + off, 16u);
            runtime->Store128(rdram, ctx, dst, value);
            ctx->vi[1] = static_cast<uint16_t>((index + 1u) & 0x3FFu);
        }
        ctx->pc = GPR_U32(ctx, 31);
    }

    void installSpriteVu0Loaders(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x0015CB70u) != nullptr)
        {
            runtime.replaceFunction(0x0015CB70u, &spriteVu0Load11);
        }
        const char *local = std::getenv("TOL_VU0_LOCAL");
        if (local != nullptr && local[0] == '0' && local[1] == '\0')
            return;
        struct Entry
        {
            uint32_t pc;
            PS2Runtime::RecompiledFunction replacement;
        };
        const Entry entries[] = {
            {0x0015C740u, &spriteVu0WriteIndexed},
            {0x0015C760u, &spriteVu0ReadIndexed},
            {0x0015BF60u, &spriteVu0Matrix},
            {0x0015C780u, &spriteVu0WriteBlock4},
            {0x0015C7B0u, &spriteVu0ReadBlock4},
            {0x0015BEE0u, &spriteVu0MatrixBEE0},
            {0x0015C090u, &spriteVu0SetViewport},
            // Kept disabled until proven safe: the generic VU0 save/restore pair and the 3D matrix helpers are
            // not needed by the 2D title sprite path and were not part of the card-path fix.
            // {0x0015BFF0u, &spriteVu0MatrixBFF0},
            // {0x0015C6E0u, &spriteVu0SetLaneX},
            // {0x0015C700u, &spriteVu0SetLaneY},
            // {0x0015C720u, &spriteVu0SetLaneZ},
            // {0x0015C7F0u, &spriteVu0MoveBlock4},
            // {0x00104510u, &spriteVu0WriteOneQword},
            // {0x00104550u, &spriteVu0ReadOneQword},
        };
        for (const Entry &entry : entries)
        {
            if (runtime.lookupFunction(entry.pc) != nullptr)
                runtime.replaceFunction(entry.pc, entry.replacement);
            else
                std::fprintf(stderr, "[vu0local] 0x%08X missing from the function table\n", entry.pc);
        }
        std::fprintf(stderr, "[vu0local] VU0 data-memory overrides installed (15C740/15C760/15BF60)\n");
    }

    void installQueueProbes(PS2Runtime &runtime)
    {
        {
            gQueueWalkPrev = runtime.lookupFunction(0x00349C00u);
            runtime.replaceFunction(0x00349C00u, &queueWalkProbe);
        }
        if (runtime.lookupFunction(0x003343E0u) != nullptr)
        {
            gQueueNextPrev = runtime.lookupFunction(0x003343E0u);
            runtime.replaceFunction(0x003343E0u, &queueNextProbe);
        }
        if (runtime.lookupFunction(0x00334530u) != nullptr)
        {
            gQueueMatchPrev = runtime.lookupFunction(0x00334530u);
            runtime.replaceFunction(0x00334530u, &queueMatchProbe);
        }
    }

    // Cost per turn, part 1: how much guest work happens inside one GS interrupt handler (0x166490, cause 2).
    // g_tolGuestTransfers counts every inter-function transfer, so the delta across the handler is its cost in
    // guest calls; comparing it with total transfers / switch-ins gives the interrupt's share of the turn budget.
    void gsIsrProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint64_t before = g_tolGuestTransfers;
        if (gGsIsrPrev != nullptr)
        {
            gGsIsrPrev(rdram, ctx, runtime);
        }
        const uint64_t after = g_tolGuestTransfers;
        // TOL_TITLE_WAKE=1: the unit start (FUN_00258F20) sets manager+0x24=1, kicks the graphics threads and then
        // parks in SleepThread (0x19A1A0). FUN_00259848 refuses to process the stream entry while manager+0x24 is
        // 1, so the parked thread must be woken each frame - the reference's VBlank does it. Wake it here while the
        // word is set (the GS interrupt runs every frame, independent of the frame tick, which bails after boot).
        static const bool sWake = std::getenv("TOL_TITLE_WAKE") != nullptr;
        if (sWake && runtime->Load32(rdram, ctx, 0x003B9A34u) == 1u)
        {
            auto &ee = runtime->eeScheduler();
            int woken = -1;
            const int32_t recorded = gBusySleeperTid.load(std::memory_order_relaxed);
            if (recorded > 0)
            {
                GuestThread *t = ee.thread(recorded);
                if (t != nullptr && t->status == EeThreadStatus::Waiting && t->wait.reason == EeWaitReason::Sleep &&
                    ee.wakeupThread(recorded, false) == 0)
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
            static uint32_t sWakes = 0u;
            if (++sWakes <= 8u || (sWakes % 300u) == 0u)
                std::fprintf(stderr, "[titlewake] #%u mgr24=1 -> woke tid=%d (recorded=%d)\n", sWakes, woken,
                             recorded);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint64_t sCalls = 0u;
        static uint64_t sTransfers = 0u;
        ++sCalls;
        sTransfers += (after - before);
        if (sEnv && (sCalls % 200u) == 0u)
        {
            std::fprintf(stderr, "[gscost] isr_calls=%llu isr_transfers=%llu avg=%.2f total_transfers=%llu\n",
                         static_cast<unsigned long long>(sCalls), static_cast<unsigned long long>(sTransfers),
                         sCalls != 0u ? static_cast<double>(sTransfers) / static_cast<double>(sCalls) : 0.0,
                         static_cast<unsigned long long>(g_tolGuestTransfers));
        }
    }

    void installGsIsrProbe(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x00166490u) != nullptr)
        {
            gGsIsrPrev = runtime.lookupFunction(0x00166490u);
            runtime.replaceFunction(0x00166490u, &gsIsrProbe);
        }
    }

    // The scene fade FUN_00204240 (vt[0x0C] of the loader object 0x63D890 after it is re-created):
    //     while (FUN_001f8480(state) != 0) yield();          <- wait before anything is drawn
    //     black overlay object; alpha at *(obj+0x20)+0x5C
    //     do { alpha += 0.04; ... yield(); } while (alpha < 1.0)      // fade in
    //     do { ... yield(); } while (i < 0x5A)                        // hold
    //     do { alpha -= 0.04; ... yield(); } while (0 < alpha)        // fade out
    // Probing the wait condition and the alpha is the only way to tell "stuck before drawing" from "fading".
    void fadeProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = GPR_U32(ctx, 4);
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        ++gFadeCalls;
        const bool ok = (obj + 0x28u < PS2_RAM_SIZE);
        const uint32_t overlayBefore = ok ? runtime->Load32(rdram, ctx, obj + 0x20u) : 0u;
        const int unitMode = ok ? static_cast<int>(runtime->Load32(rdram, ctx, obj + 0x14u)) : -1;
        dumpUnitBoundary(rdram, ctx, runtime, unitMode, false);
        if (sEnv && sCalls <= 8u)
            std::fprintf(stderr, "[fade] #%u ENTER obj=0x%08X mode(+14)=%d a(+18)=0x%08X overlay=0x%08X\n", sCalls, obj,
                         unitMode, ok ? runtime->Load32(rdram, ctx, obj + 0x18u) : 0u, overlayBefore);
        if (gFadePrev != nullptr)
        {
            gFadePrev(rdram, ctx, runtime);
        }
        dumpUnitBoundary(rdram, ctx, runtime, unitMode, true);
        const uint32_t overlayAfter = ok ? runtime->Load32(rdram, ctx, obj + 0x20u) : 0u;
        if (sEnv && sCalls <= 8u)
        {
            float alpha = -1.0f;
            if (overlayAfter >= 0x00100000u && overlayAfter + 0x60u < PS2_RAM_SIZE)
            {
                const uint32_t bits = runtime->Load32(rdram, ctx, overlayAfter + 0x5Cu);
                std::memcpy(&alpha, &bits, sizeof(alpha));
            }
            std::fprintf(stderr, "[fade] #%u EXIT  overlay=0x%08X alpha=%.3f\n", sCalls, overlayAfter, alpha);
        }
    }

    void fadeWaitProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gFadeWaitPrev != nullptr)
        {
            gFadeWaitPrev(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && (sCalls <= 12u || (sCalls % 200u) == 0u))
            std::fprintf(stderr, "[fadewait] #%u a0=0x%08X ret=0x%08X\n", sCalls, GPR_U32(ctx, 4), GPR_U32(ctx, 2));
    }

    PS2Runtime::RecompiledFunction gFadeLoopPrev = nullptr;
    PS2Runtime::RecompiledFunction gSceneA = nullptr;
    PS2Runtime::RecompiledFunction gSceneB = nullptr;
    PS2Runtime::RecompiledFunction gSceneC = nullptr;

    // The fade's mode==1 tail is the scene-start sequence:
    //     FUN_00232190(...); FUN_00285E80(...); FUN_002321B0(x, 1);
    // Everything above it is verified correct (app job one-shot, fade completes, scheduler fair, presenter 1 %), so
    // this is where "nothing is drawn" must be decided: do these run at all, and what do they return?
    void sceneStartLog(const char *tag, uint32_t n, uint32_t a0, uint32_t a1, uint32_t ret, uint32_t ra)
    {
        std::fprintf(stderr, "[scene] %s #%u a0=0x%08X a1=0x%08X ret=0x%08X ra=0x%08X\n", tag, n, a0, a1, ret, ra);
    }

    // The scene object handed to FUN_00285E80 (0x5AA170) is built by the now-verified scene start. Reading its
    // vtable names its step/draw entry; counting that entry decides between "never pumped" (port-side
    // registration) and "pumped but draws nothing" (inside the scene renderer).
    uint32_t gSceneObj = 0u;
    uint32_t gSceneVtable = 0u;
    PS2Runtime::RecompiledFunction gSceneStep10Prev = nullptr;
    PS2Runtime::RecompiledFunction gSceneStep38Prev = nullptr;
    uint64_t gSceneStep10Calls = 0u;
    uint64_t gSceneStep38Calls = 0u;

    void sceneStep10Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++gSceneStep10Calls;
        if (gSceneStep10Prev != nullptr)
        {
            gSceneStep10Prev(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_SCENE") != nullptr;
        if (sEnv && (gSceneStep10Calls <= 10u || (gSceneStep10Calls % 100u) == 0u))
            std::fprintf(stderr, "[scenestep] vt+10 #%llu a0=0x%08X\n",
                         static_cast<unsigned long long>(gSceneStep10Calls), GPR_U32(ctx, 4));
    }

    void sceneStep38Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++gSceneStep38Calls;
        if (gSceneStep38Prev != nullptr)
        {
            gSceneStep38Prev(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_SCENE") != nullptr;
        if (sEnv && (gSceneStep38Calls <= 10u || (gSceneStep38Calls % 100u) == 0u))
            std::fprintf(stderr, "[scenestep] vt+38 #%llu a0=0x%08X\n",
                         static_cast<unsigned long long>(gSceneStep38Calls), GPR_U32(ctx, 4));
    }

    PS2Runtime::RecompiledFunction gSceneStep1CPrev = nullptr;
    uint64_t gSceneStep1CCalls = 0u;
    uint64_t gSceneStep1CSceneCalls = 0u;

    void sceneStep1CProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++gSceneStep1CCalls;
        const uint32_t a0 = GPR_U32(ctx, 4);
        // Count calls whose receiver IS the scene object: logging only the first N calls hid them last run (the
        // first ten belonged to another object that shares this entry).
        if (a0 == gSceneObj)
        {
            ++gSceneStep1CSceneCalls;
        }
        if (gSceneStep1CPrev != nullptr)
        {
            gSceneStep1CPrev(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_SCENE") != nullptr;
        if (sEnv)
        {
            const bool isScene = (a0 == gSceneObj);
            // Scene CONTENT: FUN_002857C0 iterates `count(+8)` entities at `+0xC + i*4` and draws each one, so an
            // empty list draws nothing no matter how often the scene is stepped. Each entity carries its stream
            // state at +0x14C (5/6 = streaming) and its reader at +0x34; printing them separates "the scene has no
            // entities" from "entities exist but their streams never complete".
            if (isScene && a0 >= 0x00100000u && a0 + 0x40u < PS2_RAM_SIZE &&
                (gSceneStep1CSceneCalls <= 5u || (gSceneStep1CSceneCalls % 100u) == 0u))
            {
                const uint32_t count = runtime->Load32(rdram, ctx, a0 + 8u);
                std::fprintf(stderr, "[sceneobj] step=%llu scene=0x%08X count(+8)=%u +4=0x%08X +1C=%d",
                             static_cast<unsigned long long>(gSceneStep1CSceneCalls), a0, count,
                             runtime->Load32(rdram, ctx, a0 + 4u), static_cast<int>(runtime->Load32(rdram, ctx, a0 + 0x1Cu)));
                for (uint32_t i = 0u; i < count && i < 4u; ++i)
                {
                    const uint32_t e = runtime->Load32(rdram, ctx, a0 + 0xCu + i * 4u);
                    if (e < 0x00100000u || e + 0x150u >= PS2_RAM_SIZE)
                    {
                        std::fprintf(stderr, " e%u=0x%08X(bad)", i, e);
                        continue;
                    }
                    // +0x30 is the entity's renderer: FUN_00285E80 and FUN_00292810 (draw) are no-ops when it is 0.
                    std::fprintf(stderr,
                                 " e%u=0x%08X[st14C=%d c148=%u r30=0x%08X rd34=0x%08X s2C=0x%08X t14=%d]",
                                 i, e, static_cast<int>(runtime->Load32(rdram, ctx, e + 0x14Cu)),
                                 static_cast<unsigned>(runtime->Load8(rdram, ctx, e + 0x148u)),
                                 runtime->Load32(rdram, ctx, e + 0x30u), runtime->Load32(rdram, ctx, e + 0x34u),
                                 runtime->Load32(rdram, ctx, e + 0x2Cu),
                                 static_cast<int>(runtime->Load32(rdram, ctx, e + 0x14u)));
                }
                std::fprintf(stderr, "\n");
            }
            if (isScene && gSceneStep1CSceneCalls <= 5u)
                std::fprintf(stderr, "[scenestep] vt+1C SCENE #%llu (total %llu) a0=0x%08X\n",
                             static_cast<unsigned long long>(gSceneStep1CSceneCalls),
                             static_cast<unsigned long long>(gSceneStep1CCalls), a0);
            else if (!isScene && gSceneStep1CCalls <= 3u)
                std::fprintf(stderr, "[scenestep] vt+1C other  #%llu a0=0x%08X\n",
                             static_cast<unsigned long long>(gSceneStep1CCalls), a0);
            if ((gSceneStep1CCalls % 200u) == 0u)
                std::fprintf(stderr, "[scenestep] vt+1C SUMMARY total=%llu sceneObject=%llu\n",
                             static_cast<unsigned long long>(gSceneStep1CCalls),
                             static_cast<unsigned long long>(gSceneStep1CSceneCalls));
        }
    }

    // Called from sceneBProbe (FUN_00285E80) with the scene object in a0.
    void sceneObjectDiscovery(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t obj)
    {
        if (gSceneVtable != 0u || obj < 0x00100000u || obj + 0x40u >= PS2_RAM_SIZE)
            return;
        gSceneObj = obj;
        gSceneVtable = runtime->Load32(rdram, ctx, obj);
        std::fprintf(stderr, "[scenestep] scene obj=0x%08X vtable=0x%08X slots:", obj, gSceneVtable);
        for (uint32_t off = 0u; off <= 0x3Cu; off += 4u)
            std::fprintf(stderr, " +%X=%08X", off, runtime->Load32(rdram, ctx, gSceneVtable + off));
        std::fprintf(stderr, "\n");
        if (gSceneVtable < 0x00100000u || gSceneVtable + 0x40u >= PS2_RAM_SIZE)
            return;
        const uint32_t step10 = runtime->Load32(rdram, ctx, gSceneVtable + 0x10u);
        const uint32_t step38 = runtime->Load32(rdram, ctx, gSceneVtable + 0x38u);
        // The engine (FUN_00232110) steps its children through vtable[0x1C], so +0x1C is the slot a pump actually
        // calls. Instrument it too - the earlier +0x38-only count could have been the wrong slot.
        const uint32_t step1C = runtime->Load32(rdram, ctx, gSceneVtable + 0x1Cu);
        const uint32_t engine = 0x004E9D70u;
        std::fprintf(stderr, "[scenestep] engine 0x%08X children: +0C=0x%08X +10=0x%08X +18=0x%08X\n", engine,
                     runtime->Load32(rdram, ctx, engine + 0x0Cu),
                     runtime->Load32(rdram, ctx, engine + 0x10u),
                     runtime->Load32(rdram, ctx, engine + 0x18u));
        if (step1C >= 0x00100000u && runtime->lookupFunction(step1C) != nullptr)
        {
            gSceneStep1CPrev = runtime->lookupFunction(step1C);
            runtime->replaceFunction(step1C, &sceneStep1CProbe);
            std::fprintf(stderr, "[scenestep] installed vt+1C = 0x%08X\n", step1C);
        }
        if (step10 >= 0x00100000u && runtime->lookupFunction(step10) != nullptr)
        {
            gSceneStep10Prev = runtime->lookupFunction(step10);
            runtime->replaceFunction(step10, &sceneStep10Probe);
            std::fprintf(stderr, "[scenestep] installed vt+10 = 0x%08X\n", step10);
        }
        if (step38 >= 0x00100000u && step38 != step10 && runtime->lookupFunction(step38) != nullptr)
        {
            gSceneStep38Prev = runtime->lookupFunction(step38);
            runtime->replaceFunction(step38, &sceneStep38Probe);
            std::fprintf(stderr, "[scenestep] installed vt+38 = 0x%08X\n", step38);
        }
    }

    void sceneAProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t a0 = GPR_U32(ctx, 4);
        const uint32_t a1 = GPR_U32(ctx, 5);
        if (gSceneA != nullptr)
        {
            gSceneA(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_SCENE") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && (sCalls <= 10u || (sCalls % 100u) == 0u))
            sceneStartLog("232190", sCalls, a0, a1, GPR_U32(ctx, 2), GPR_U32(ctx, 31));
    }

    void sceneBProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t a0 = GPR_U32(ctx, 4);
        const uint32_t a1 = GPR_U32(ctx, 5);
        if (gSceneB != nullptr)
        {
            gSceneB(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_SCENE") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && (sCalls <= 10u || (sCalls % 100u) == 0u))
            sceneStartLog("285e80", sCalls, a0, a1, GPR_U32(ctx, 2), GPR_U32(ctx, 31));
        // One-shot RAM snapshot at the scene start: the same call happens at the same point in the reference
        // emulator, so the two dumps are directly comparable.
        if (const char *const dumpSpec = std::getenv("TOL_DUMP_RAM_SCENE"))
        {
            static bool sDumped = false;
            if (!sDumped)
            {
                sDumped = true;
                char path[640];
                std::snprintf(path, sizeof(path), "%s", std::strrchr(dumpSpec, ',') != nullptr
                                                          ? std::strrchr(dumpSpec, ',') + 1
                                                          : "scene_dump.bin");
                dumpRamOnce(dumpSpec, rdram, ctx, runtime, path);
            }
        }
        // FUN_00285E80 receives the scene object in a0: discover its vtable and instrument its step slots.
        sceneObjectDiscovery(runtime, rdram, ctx, a0);
    }

    void sceneCProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t a0 = GPR_U32(ctx, 4);
        const uint32_t a1 = GPR_U32(ctx, 5);
        if (gSceneC != nullptr)
        {
            gSceneC(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_SCENE") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && (sCalls <= 10u || (sCalls % 100u) == 0u))
            sceneStartLog("2321b0", sCalls, a0, a1, GPR_U32(ctx, 2), GPR_U32(ctx, 31));
    }

    // Timestamps manager teardowns so the create -> clear order for global 0x3DB31C is visible.
    void logManagerClear(const char *tag, PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
    {
        static uint64_t sT0 = 0u;
        static uint64_t sN = 0u;
        const uint64_t now = GetTickCount64();
        if (sT0 == 0u)
        {
            sT0 = now;
        }
        ++sN;
        static const bool sEnv = std::getenv("TOL_TRACE_SCENE") != nullptr;
        if (sEnv && sN <= 24u)
            std::fprintf(stderr, "[scenetest] clearManager by %s at t=%llums (global now 0x%08X)\n", tag,
                         static_cast<unsigned long long>(now - sT0), runtime->Load32(rdram, ctx, 0x003DB31Cu));
    }

    // Shared logger for the create/destroy call sites of the manager at 0x3DB31C.
    void logSceneSite(const char *tag, uint32_t n, uint32_t ra, uint32_t a0, uint32_t mgr)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_SCENE") != nullptr;
        if (sEnv && (n <= 10u || (n % 100u) == 0u))
            std::fprintf(stderr, "[scenetest] site %s #%u ra=0x%08X a0=0x%08X mgr=0x%08X\n", tag, n, ra, a0, mgr);
    }

    // Loader TCB 0x4079A0: state(+0x1F0), wait channel(+0x1F1), activate latch(+499 = +0x1F3), alive(+0x1AC),
    // step callback(+0x1B0), resume pc(+0x1B4). Logged only on change so the transition history stays readable.
    void logLoaderTcb(const char *tag, PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
    {
        const uint32_t tcb = 0x004079A0u;
        static uint32_t sState = 0xFFFFFFFFu;
        static uint32_t sChan = 0xFFFFFFFFu;
        static uint32_t sLatch = 0xFFFFFFFFu;
        static uint32_t sAlive = 0xFFFFFFFFu;
        static uint64_t sT0 = 0u;
        const uint64_t now = GetTickCount64();
        if (sT0 == 0u)
        {
            sT0 = now;
        }
        const uint32_t st = runtime->Load8(rdram, ctx, tcb + 0x1F0u) & 0xFFu;
        const uint32_t ch = runtime->Load8(rdram, ctx, tcb + 0x1F1u) & 0xFFu;
        const uint32_t la = runtime->Load8(rdram, ctx, tcb + 0x1F3u) & 0xFFu;
        const uint32_t al = runtime->Load32(rdram, ctx, tcb + 0x1ACu);
        // Regime snapshot is updated unconditionally so the runtime's turn-cost line is never blank.
        tol_state::g_loaderState = st;
        tol_state::g_loaderChan = ch;
        tol_state::g_loaderAlive = al;
        static const bool sEnv = std::getenv("TOL_TRACE_SCENE") != nullptr;
        if (!sEnv)
        {
            return;
        }
        if (st == sState && ch == sChan && la == sLatch && al == sAlive)
        {
            return;
        }
        sState = st;
        sChan = ch;
        sLatch = la;
        sAlive = al;
        const uint32_t depth = runtime->Load32(rdram, ctx, 0x003DB1A0u);
        const uint32_t curTcb =
            depth < 0x40u ? runtime->Load32(rdram, ctx, 0x0048F750u + depth * 0x1D0u) : 0u;
        const uint32_t lPrev = runtime->Load32(rdram, ctx, tcb + 0x1F8u);
        const uint32_t lNext = runtime->Load32(rdram, ctx, tcb + 0x1FCu);
        const uint32_t lHead = runtime->Load32(rdram, ctx, 0x003DB194u);
        const uint32_t lTail = runtime->Load32(rdram, ctx, 0x003DB198u);
        const uint32_t w4 = runtime->Load16(rdram, ctx, 0x0048F578u) & 0xFFFFu;
        const uint32_t predNext = lPrev != 0u ? runtime->Load32(rdram, ctx, lPrev + 0x1FCu) : 0u;
        const uint32_t succPrev = lNext != 0u ? runtime->Load32(rdram, ctx, lNext + 0x1F8u) : 0u;
        std::fprintf(stderr,
                     "[tcb] %s t=%llums state(+1F0)=%u chan(+1F1)=%u latch(+1F3)=%u alive(+1AC)=%u "
                     "cb(+1B0)=0x%08X resume(+1B4)=0x%08X | depth=%u cur=0x%08X "
                     "link prev(+1F8)=0x%08X next(+1FC)=0x%08X head=0x%08X tail=0x%08X wait4=%u "
                     "predNext=0x%08X succPrev=0x%08X %s\n",
                     tag, static_cast<unsigned long long>(now - sT0), st, ch, la, al,
                     runtime->Load32(rdram, ctx, tcb + 0x1B0u), runtime->Load32(rdram, ctx, tcb + 0x1B4u),
                     depth, curTcb, lPrev, lNext, lHead, lTail, w4, predNext, succPrev,
                     (lPrev != 0u && predNext != tcb) ? "BROKEN-LINK(prev.next!=tcb)" : "link-ok");
    }

    // Microsecond clock for per-call costing of FUN_00165ad0's inner loop.
    inline uint64_t loopQpc()
    {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return static_cast<uint64_t>(t.QuadPart);
    }

    inline uint64_t loopQpcFreq()
    {
        static uint64_t sFreq = 0u;
        if (sFreq == 0u)
        {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            sFreq = static_cast<uint64_t>(f.QuadPart);
        }
        return sFreq;
    }

    uint64_t g_iterStartQpc = 0u;
    uint64_t g_maxUs = 0u;
    const char *g_maxTag = "-";
    uint64_t g_iterSumUs = 0u;
    uint64_t g_iterVb0 = 0u;
    uint64_t g_lastVbSeen = 0u;
    const char *g_lastVbTag = "-";

    // Logs how many VBlank events elapsed between this bracket and the previous one, naming the call whose window
    // consumed them. This answers "which call inside an iteration waits on multiple VBlanks".
    void logVBlankGap(const char *tag)
    {
        static const bool sEnv = std::getenv("TOL_VBLANK_GAP") != nullptr;
        if (!sEnv)
        {
            return;
        }
        const uint64_t vb = g_tolVBlankTicks.load();
        if (g_lastVbSeen != 0u && vb != g_lastVbSeen)
        {
            std::fprintf(stderr, "[vbgap] after %s: +%llu vblank(s)\n", g_lastVbTag,
                         static_cast<unsigned long long>(vb - g_lastVbSeen));
        }
        g_lastVbSeen = vb;
        g_lastVbTag = tag;
    }

    // Bracket a main-loop call with the TCB change-detector (entry only): since consecutive brackets are adjacent
    // statements, a change first seen at bracket N's entry happened inside bracket N-1 - which names the writer.
    // Also costs the call, logging any single call slower than 5 ms so the growing one names itself.
    template <int I>
    void installLoopBracket(PS2Runtime &runtime, uint32_t addr, const char *tag)
    {
        static PS2Runtime::RecompiledFunction sPrev = nullptr;
        static const char *sTag = tag;
        (void)I;
        if (sPrev != nullptr || runtime.lookupFunction(addr) == nullptr)
        {
            return;
        }
        sPrev = runtime.lookupFunction(addr);
        runtime.replaceFunction(addr, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
            logVBlankGap(sTag);
            logLoaderTcb(sTag, rt, rdram, ctx);
            const uint64_t t0 = loopQpc();
            if (sPrev != nullptr)
            {
                sPrev(rdram, ctx, rt);
            }
            const uint64_t us = (loopQpc() - t0) * 1000000ull / loopQpcFreq();
            g_iterSumUs += us;
            if (us > g_maxUs)
            {
                g_maxUs = us;
                g_maxTag = sTag;
            }
        });
    }

    // Entity 0x4E9DB0 (engine child +0x0C, class vtable 0x3D4AC0). Its init FUN_00230810 deliberately sets
    // mode(+0x14)=1 and source(+0x18)=source2(+0x1C)=0, so a setter must run later. This sampler proves whether any
    // writer ever runs: it logs only on change.
    void logEntityState(const char *tag, PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_SCENE") != nullptr;
        if (!sEnv)
        {
            return;
        }
        const uint32_t e = 0x004E9DB0u;
        static uint32_t sSig = 0xFFFFFFFFu;
        const uint32_t f14 = runtime->Load8(rdram, ctx, e + 0x14u) & 0xFFu;
        const uint32_t f18 = runtime->Load32(rdram, ctx, e + 0x18u);
        const uint32_t f1C = runtime->Load32(rdram, ctx, e + 0x1Cu);
        const uint32_t f158 = runtime->Load32(rdram, ctx, e + 0x158u);
        const uint32_t f160 = runtime->Load32(rdram, ctx, e + 0x160u);
        const uint32_t f28 = runtime->Load8(rdram, ctx, e + 0x28u) & 0xFFu;
        const uint32_t f2A8 = runtime->Load8(rdram, ctx, e + 0x2A8u) & 0xFFu;
        const uint32_t sig = f14 ^ (f18 * 3u) ^ (f1C * 5u) ^ (f158 * 7u) ^ (f160 * 11u) ^ (f28 * 13u) ^ (f2A8 * 17u);
        if (sig == sSig)
        {
            return;
        }
        sSig = sig;
        std::fprintf(stderr,
                     "[entity] %s mode(+14)=%u src18=0x%08X src1C=0x%08X f158=%u f160=%u pending(+28)=%u f2A8=%u\n", tag,
                     f14, f18, f1C, f158, f160, f28, f2A8);
    }

    // The scene-entry record at 0x4E9140 (0x18 bytes, partition 0). Count = (word0 >> 2). A change-detector answers
    // whether it is ever non-zero - i.e. whether anything ever registered scene entries.
    void logSceneRecord(const char *tag, PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
    {
        static const bool sEnv = std::getenv("TOL_SCENE") != nullptr;
        if (!sEnv)
        {
            return;
        }
        static uint64_t sSig = ~0ull;
        const uint32_t base = 0x004E9140u;
        uint32_t w[6] = {0, 0, 0, 0, 0, 0};
        uint64_t sig = 0u;
        for (int i = 0; i < 6; ++i)
        {
            w[i] = runtime->Load32(rdram, ctx, base + static_cast<uint32_t>(i) * 4u);
            sig = sig * 131u + w[i];
        }
        if (sig == sSig)
        {
            return;
        }
        sSig = sig;
        std::fprintf(stderr,
                     "[srec] %s w=%08X %08X %08X %08X %08X %08X | count=%u p2=%u p4=%u p6=0x%04X thr=0x%08X\n", tag,
                     w[0], w[1], w[2], w[3], w[4], w[5], (w[0] >> 2) & 0x3FFFu, w[0] & 0xFFFFu,
                     (w[1] & 0xFFFFu), (w[1] >> 16) & 0xFFFFu, w[3]);
    }

    void installSceneStartProbes(PS2Runtime &runtime)
    {
        // FUN_00232110 is the engine's per-frame step: it calls vtable[0x1C] on the engine's three children at
        // +0x0C, +0x10, +0x18. Sampling those fields at step time says whether the scene (0x5AA170) is present
        // when the pump runs.
        if (runtime.lookupFunction(0x00232110u) != nullptr)
        {
            static const bool sEnv = std::getenv("TOL_TRACE_SCENE") != nullptr;
            static PS2Runtime::RecompiledFunction sPrev = runtime.lookupFunction(0x00232110u);
            static uint32_t sCalls = 0u;
            runtime.replaceFunction(0x00232110u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        const uint32_t engine = GPR_U32(ctx, 4);
                                        static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                        static uint32_t calls = 0u;
                                        ++calls;
                                        if (env && (calls <= 12u || (calls % 50u) == 0u))
                                        {
                                            // The pump calls (*child->vt[0x1C])(child) for +0x0C, +0x10, +0x18.
                                            // Resolve each child's vtable and the exact vt[0x1C] target here, at step
                                            // time - that names the function the scene's dispatch really reaches.
                                            const uint32_t c0 = runtime->Load32(rdram, ctx, engine + 0x0Cu);
                                            const uint32_t c1 = runtime->Load32(rdram, ctx, engine + 0x10u);
                                            const uint32_t c2 = runtime->Load32(rdram, ctx, engine + 0x18u);
                                            std::fprintf(stderr,
                                                         "[enginestep] #%u engine=0x%08X "
                                                         "+0C=0x%08X(vt=0x%08X,vt1C=0x%08X) "
                                                         "+10=0x%08X(vt=0x%08X,vt1C=0x%08X) "
                                                         "+18=0x%08X(vt=0x%08X,vt1C=0x%08X)\n",
                                                         calls, engine, c0, runtime->Load32(rdram, ctx, c0),
                                                         runtime->Load32(rdram, ctx,
                                                                         runtime->Load32(rdram, ctx, c0) + 0x1Cu),
                                                         c1, runtime->Load32(rdram, ctx, c1),
                                                         runtime->Load32(rdram, ctx,
                                                                         runtime->Load32(rdram, ctx, c1) + 0x1Cu),
                                                         c2, runtime->Load32(rdram, ctx, c2),
                                                         runtime->Load32(rdram, ctx,
                                                                         runtime->Load32(rdram, ctx, c2) + 0x1Cu));
                                        }
                                        if (sPrev != nullptr)
                                        {
                                            sPrev(rdram, ctx, runtime);
                                        }
                                        if (env && (calls <= 12u || (calls % 50u) == 0u))
                                            std::fprintf(stderr, "[enginestep] #%u after children +18=0x%08X\n", calls,
                                                         runtime->Load32(rdram, ctx, engine + 0x18u));
                                    });
        }

        // FUN_00164F80 is the game's frame loop and it calls the engine tick FUN_001ee060 only inside
        // `while (taskIsBusy)`. Sampling the tick's wall-clock spacing says whether the loop is spinning with no
        // busy task (rare bursts) or blocked per iteration (a slow wait) - the difference between a queue bug and
        // a wait bug.
        if (runtime.lookupFunction(0x001EE060u) != nullptr)
        {
            static PS2Runtime::RecompiledFunction sTickPrev = runtime.lookupFunction(0x001EE060u);
            runtime.replaceFunction(0x001EE060u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                        static uint64_t first = 0u;
                                        static uint64_t prev = 0u;
                                        static uint32_t calls = 0u;
                                        const uint64_t now = GetTickCount64();
                                        if (first == 0u)
                                        {
                                            first = now;
                                        }
                                        ++calls;
                                        if (env && (calls <= 25u || (calls % 50u) == 0u))
                                            std::fprintf(stderr,
                                                         "[tick] #%u t=%llums dt=%llums task=0x%08X "
                                                         "mgr=0x%08X mgrVt=0x%08X\n",
                                                         calls,
                                                         static_cast<unsigned long long>(now - first),
                                                         static_cast<unsigned long long>(now - prev),
                                                         runtime->Load32(rdram, ctx, 0x003DB1F8u),
                                                         runtime->Load32(rdram, ctx, 0x003DB31Cu),
                                                         runtime->Load32(
                                                             rdram, ctx,
                                                             runtime->Load32(rdram, ctx, 0x003DB31Cu)));
                                        prev = now;
                                        logLoaderTcb("tick", runtime, rdram, ctx);
                                        logEntityState("tick", runtime, rdram, ctx);
                                        logSceneRecord("tick", runtime, rdram, ctx);
                                        if (sTickPrev != nullptr)
                                        {
                                            sTickPrev(rdram, ctx, runtime);
                                        }
                                    });
        }

        // The scene's streaming step skips every entry unless FUN_00197668(entry[0x2C]) == 3. Sample the live
        // status byte and the handle's header so we can see which state the reader actually sits in.
        if (runtime.lookupFunction(0x00197668u) != nullptr)
        {
            static PS2Runtime::RecompiledFunction sStatPrev = runtime.lookupFunction(0x00197668u);
            runtime.replaceFunction(0x00197668u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        const uint32_t h = GPR_U32(ctx, 4);
                                        if (sStatPrev != nullptr)
                                        {
                                            sStatPrev(rdram, ctx, runtime);
                                        }
                                        static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                        static uint32_t calls = 0u;
                                        ++calls;
                                        if (env && (calls <= 20u || (calls % 500u) == 0u))
                                        {
                                            std::fprintf(stderr,
                                                         "[ioread] #%u handle=0x%08X status=%u hdr=", calls, h,
                                                         GPR_U32(ctx, 2) & 0xFFu);
                                            for (uint32_t i = 0u; i < 8u; ++i)
                                                std::fprintf(stderr, "%02X",
                                                             runtime->Load8(rdram, ctx, h + i) & 0xFFu);
                                            std::fprintf(stderr, "\n");
                                        }
                                    });
        }

        // FUN_002855E0 only accepts a streamed chunk when its magic is 0x53504C54 ("TLPS") - counted here via
        // FUN_00108F50, the accept path. FUN_002857C0 then commits each entry via FUN_00292800/00292810 per step.
        {
            static uint64_t sMagic = 0u;
            static uint64_t sCommit0 = 0u;
            static uint64_t sCommit1 = 0u;
            static uint64_t sStep = 0u;
            static PS2Runtime::RecompiledFunction sMagicPrev = nullptr;
            static PS2Runtime::RecompiledFunction sCommit0Prev = nullptr;
            static PS2Runtime::RecompiledFunction sCommit1Prev = nullptr;
            static PS2Runtime::RecompiledFunction sStepPrev = nullptr;
            if (sMagicPrev == nullptr && runtime.lookupFunction(0x00108F50u) != nullptr)
            {
                sMagicPrev = runtime.lookupFunction(0x00108F50u);
                runtime.replaceFunction(0x00108F50u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sMagic;
                                            if (sMagicPrev != nullptr)
                                            {
                                                sMagicPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sCommit0Prev == nullptr && runtime.lookupFunction(0x00292810u) != nullptr)
            {
                sCommit0Prev = runtime.lookupFunction(0x00292810u);
                runtime.replaceFunction(0x00292810u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sCommit0;
                                            // FUN_00292810 takes ONE argument: a0 = entry (see its disassembly:
                                            // lwc1 f1,0x140(a0); lw a0,0x30(a0)). It drives entry[0x30], the drawable
                                            // object. If entry[0x30] is null every per-frame update is a no-op.
                                            const uint32_t entry = GPR_U32(ctx, 4);
                                            uint32_t e30 = 0u, e140 = 0u, e14C = 0u, e34 = 0u;
                                            if (entry >= 0x00100000u && entry + 0x150u < PS2_RAM_SIZE)
                                            {
                                                e30 = runtime->Load32(rdram, ctx, entry + 0x30u);
                                                e140 = runtime->Load32(rdram, ctx, entry + 0x140u);
                                                e14C = runtime->Load32(rdram, ctx, entry + 0x14Cu);
                                                e34 = runtime->Load32(rdram, ctx, entry + 0x34u);
                                            }
                                            if (sCommit0Prev != nullptr)
                                            {
                                                sCommit0Prev(rdram, ctx, runtime);
                                            }
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sCommit0 <= 8u || (sCommit0 % 200u) == 0u))
                                            {
                                                float scale = 0.0f;
                                                std::memcpy(&scale, &e140, sizeof(scale));
                                                std::fprintf(stderr,
                                                             "[scenestream] commit #%llu entry=0x%08X "
                                                             "drawObj(e30)=0x%08X file(e34)=0x%08X "
                                                             "state(e14C)=%u scale(e140)=%.3f\n",
                                                             static_cast<unsigned long long>(sCommit0), entry, e30,
                                                             e34, e14C, scale);
                                            }
                                        });
            }
            if (sCommit1Prev == nullptr && runtime.lookupFunction(0x00292800u) != nullptr)
            {
                sCommit1Prev = runtime.lookupFunction(0x00292800u);
                runtime.replaceFunction(0x00292800u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sCommit1;
                                            if (sCommit1Prev != nullptr)
                                            {
                                                sCommit1Prev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sStepPrev == nullptr && runtime.lookupFunction(0x00285410u) != nullptr)
            {
                sStepPrev = runtime.lookupFunction(0x00285410u);
                runtime.replaceFunction(0x00285410u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sStep;
                                            if (sStepPrev != nullptr)
                                            {
                                                sStepPrev(rdram, ctx, runtime);
                                            }
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sStep % 100u) == 0u)
                                                std::fprintf(stderr,
                                                             "[scenestream] steps=%llu tlpsAccept=%llu "
                                                             "commit810=%llu commit800=%llu\n",
                                                             static_cast<unsigned long long>(sStep),
                                                             static_cast<unsigned long long>(sMagic),
                                                             static_cast<unsigned long long>(sCommit0),
                                                             static_cast<unsigned long long>(sCommit1));
                                        });
            }
        }

        // The step resets an entry (state -> 0, stream closed) whenever FUN_001a1460(entry[0x30]) says the draw
        // object's status byte is 5. Sample that byte and count the resets - if it is always 5, every entry is
        // wiped every frame and the pipeline can never advance.
        {
            static uint64_t sVisChecks = 0u;
            static uint64_t sResets = 0u;
            static PS2Runtime::RecompiledFunction sVisPrev = nullptr;
            static PS2Runtime::RecompiledFunction sResetPrev = nullptr;
            if (sVisPrev == nullptr && runtime.lookupFunction(0x001A1460u) != nullptr)
            {
                sVisPrev = runtime.lookupFunction(0x001A1460u);
                runtime.replaceFunction(0x001A1460u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            const uint32_t obj = GPR_U32(ctx, 4);
                                            uint32_t status = 0xFFFFFFFFu;
                                            if (obj >= 0x00100000u && obj + 8u < PS2_RAM_SIZE)
                                                status = runtime->Load8(rdram, ctx, obj + 1u) & 0xFFu;
                                            ++sVisChecks;
                                            if (sVisPrev != nullptr)
                                            {
                                                sVisPrev(rdram, ctx, runtime);
                                            }
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sVisChecks <= 8u || (sVisChecks % 500u) == 0u))
                                                std::fprintf(stderr,
                                                             "[scenetest] vis #%llu obj=0x%08X status(+1)=%u "
                                                             "=> %s (resets so far %llu)\n",
                                                             static_cast<unsigned long long>(sVisChecks), obj,
                                                             status, status == 5u ? "RESET entry" : "keep",
                                                             static_cast<unsigned long long>(sResets));
                                        });
            }
            if (sResetPrev == nullptr && runtime.lookupFunction(0x00292610u) != nullptr)
            {
                sResetPrev = runtime.lookupFunction(0x00292610u);
                runtime.replaceFunction(0x00292610u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sResets;
                                            const uint32_t entry = GPR_U32(ctx, 4);
                                            if (sResetPrev != nullptr)
                                            {
                                                sResetPrev(rdram, ctx, runtime);
                                            }
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sResets <= 6u || (sResets % 200u) == 0u))
                                                std::fprintf(stderr,
                                                             "[scenetest] RESET #%llu entry=0x%08X\n",
                                                             static_cast<unsigned long long>(sResets), entry);
                                        });
            }
        }

        // FUN_002311B0 is the kick: when entity[0x160]==2 and entity[0x2A8]!=1, entity[0x158]==2 sets the entry to
        // state 1 (FUN_002928b0) then runs the state-1 handler (FUN_002928f0 -> 7); ==3 does the 2 -> 7 pair.
        // Sample the three gates and which entry each entity owns.
        if (runtime.lookupFunction(0x002311B0u) != nullptr)
        {
            static PS2Runtime::RecompiledFunction sKickPrev = runtime.lookupFunction(0x002311B0u);
            runtime.replaceFunction(0x002311B0u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        const uint32_t e = GPR_U32(ctx, 4);
                                        uint32_t f158 = 0u, f160 = 0u, f2A8 = 0u, entry = 0u;
                                        if (e >= 0x00100000u && e + 0x2B0u < PS2_RAM_SIZE)
                                        {
                                            f158 = runtime->Load32(rdram, ctx, e + 0x158u);
                                            f160 = runtime->Load32(rdram, ctx, e + 0x160u);
                                            f2A8 = runtime->Load8(rdram, ctx, e + 0x2A8u) & 0xFFu;
                                            entry = runtime->Load32(rdram, ctx, e + 0x0Cu);
                                        }
                                        static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                        static uint32_t calls = 0u;
                                        ++calls;
                                        if (env && (calls <= 10u || (calls % 200u) == 0u))
                                            std::fprintf(stderr,
                                                         "[scenetest] kick #%u entity=0x%08X entry=0x%08X "
                                                         "f158=%u f160=%u f2A8=%u -> %s\n",
                                                         calls, e, entry, f158, f160, f2A8,
                                                         (f160 == 2u && f2A8 != 1u && (f158 == 2u || f158 == 3u))
                                                             ? "KICKS"
                                                             : "no-op");
                                        if (sKickPrev != nullptr)
                                        {
                                            sKickPrev(rdram, ctx, runtime);
                                        }
                                    });
        }

        // FUN_00230a50 is engine child +0x0C's vtable[0x1C]: the entity step. It is gated on
        // *(char*)(entity+0x14) == 1, then calls FUN_00230ad0 -> FUN_002311b0 (the entry kick). Sample the gate
        // and everything downstream so a single run says which condition stops the chain.
        if (runtime.lookupFunction(0x00230A50u) != nullptr)
        {
            static PS2Runtime::RecompiledFunction sEntPrev = runtime.lookupFunction(0x00230A50u);
            runtime.replaceFunction(0x00230A50u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        const uint32_t e = GPR_U32(ctx, 4);
                                        uint32_t mode14 = 0xFFFFFFFFu, f158 = 0u, f160 = 0u, f28 = 0u, entry = 0u;
                                        uint32_t f18 = 0u, f1C = 0u;
                                        if (e >= 0x00100000u && e + 0x2B0u < PS2_RAM_SIZE)
                                        {
                                            mode14 = runtime->Load8(rdram, ctx, e + 0x14u) & 0xFFu;
                                            f158 = runtime->Load32(rdram, ctx, e + 0x158u);
                                            f160 = runtime->Load32(rdram, ctx, e + 0x160u);
                                            f28 = runtime->Load8(rdram, ctx, e + 0x28u) & 0xFFu;
                                            f18 = runtime->Load32(rdram, ctx, e + 0x18u);
                                            f1C = runtime->Load32(rdram, ctx, e + 0x1Cu);
                                            entry = runtime->Load32(rdram, ctx, e + 0x0Cu);
                                        }
                                        static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                        static uint32_t calls = 0u;
                                        ++calls;
                                        if (env && (calls <= 10u || (calls % 200u) == 0u))
                                            std::fprintf(stderr,
                                                         "[scenetest] entstep #%u entity=0x%08X mode(+14)=%u %s | "
                                                         "f158=%u f160=%u pending(+28)=%u src(+18)=0x%08X "
                                                         "src(+1C)=0x%08X entry(+0C)=0x%08X\n",
                                                         calls, e, mode14,
                                                         mode14 == 1u ? "RUNS" : "SKIPPED", f158, f160, f28, f18,
                                                         f1C, entry);
                                        if (sEntPrev != nullptr)
                                        {
                                            sEntPrev(rdram, ctx, runtime);
                                        }
                                    });
        }

        // The scene's own load requests: FUN_00285bc0 sets entry state 2 (FUN_00292930) and FUN_00285c90 sets
        // state 4 (FUN_00292a40). If these never run, the scene's four entries can never enter the pipeline.
        {
            static uint64_t sReqA = 0u;
            static uint64_t sReqB = 0u;
            static uint64_t sSlot28 = 0u;
            static PS2Runtime::RecompiledFunction sReqAPrev = nullptr;
            static PS2Runtime::RecompiledFunction sReqBPrev = nullptr;
            static PS2Runtime::RecompiledFunction sSlot28Prev = nullptr;
            if (sReqAPrev == nullptr && runtime.lookupFunction(0x00285BC0u) != nullptr)
            {
                sReqAPrev = runtime.lookupFunction(0x00285BC0u);
                runtime.replaceFunction(0x00285BC0u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sReqA;
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sReqA <= 5u || (sReqA % 200u) == 0u))
                                                std::fprintf(stderr, "[scenetest] sceneReq2 #%llu a0=0x%08X\n",
                                                             static_cast<unsigned long long>(sReqA), GPR_U32(ctx, 4));
                                            if (sReqAPrev != nullptr)
                                            {
                                                sReqAPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sReqBPrev == nullptr && runtime.lookupFunction(0x00285C90u) != nullptr)
            {
                sReqBPrev = runtime.lookupFunction(0x00285C90u);
                runtime.replaceFunction(0x00285C90u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sReqB;
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sReqB <= 5u || (sReqB % 200u) == 0u))
                                                std::fprintf(stderr, "[scenetest] sceneReq4 #%llu a0=0x%08X\n",
                                                             static_cast<unsigned long long>(sReqB), GPR_U32(ctx, 4));
                                            if (sReqBPrev != nullptr)
                                            {
                                                sReqBPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sSlot28Prev == nullptr && runtime.lookupFunction(0x002895F0u) != nullptr)
            {
                sSlot28Prev = runtime.lookupFunction(0x002895F0u);
                runtime.replaceFunction(0x002895F0u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sSlot28;
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sSlot28 <= 5u || (sSlot28 % 200u) == 0u))
                                                std::fprintf(stderr, "[scenetest] sceneVt28 #%llu a0=0x%08X\n",
                                                             static_cast<unsigned long long>(sSlot28),
                                                             GPR_U32(ctx, 4));
                                            if (sSlot28Prev != nullptr)
                                            {
                                                sSlot28Prev(rdram, ctx, runtime);
                                            }
                                        });
            }
        }

        // Two-and-only-two triggers can start a load: script opcode 0x18 (FUN_0027d0f0 -> FUN_00285b60 ->
        // FUN_001ed680 -> FUN_00285c90, state 4) and the map streamer FUN_0029ce60 (scene vt+0xFC ->
        // FUN_00285bc0, state 2). Count both, and sample the VM's own delta gate (it returns unless param_1 >= 1.0).
        {
            static uint64_t sVm = 0u;
            static uint64_t sOp18 = 0u;
            static uint64_t sMap = 0u;
            static PS2Runtime::RecompiledFunction sVmPrev = nullptr;
            static PS2Runtime::RecompiledFunction sOp18Prev = nullptr;
            static PS2Runtime::RecompiledFunction sMapPrev = nullptr;
            if (sVmPrev == nullptr && runtime.lookupFunction(0x0027D0F0u) != nullptr)
            {
                sVmPrev = runtime.lookupFunction(0x0027D0F0u);
                runtime.replaceFunction(0x0027D0F0u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sVm;
                                            const uint32_t d = GPR_U32(ctx, 4);
                                            float dt = 0.0f;
                                            std::memcpy(&dt, &d, sizeof(dt));
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sVm <= 6u || (sVm % 200u) == 0u))
                                                std::fprintf(stderr,
                                                             "[scenetest] scriptVM #%llu dt=%.5f (0x%08X) %s | "
                                                             "op18=%llu map=%llu\n",
                                                             static_cast<unsigned long long>(sVm), dt, d,
                                                             dt < 1.0f ? "RETURNS EARLY" : "steps",
                                                             static_cast<unsigned long long>(sOp18),
                                                             static_cast<unsigned long long>(sMap));
                                            if (sVmPrev != nullptr)
                                            {
                                                sVmPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sOp18Prev == nullptr && runtime.lookupFunction(0x00285B60u) != nullptr)
            {
                sOp18Prev = runtime.lookupFunction(0x00285B60u);
                runtime.replaceFunction(0x00285B60u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sOp18;
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sOp18 <= 8u || (sOp18 % 100u) == 0u))
                                                std::fprintf(stderr,
                                                             "[scenetest] OPCODE18 lookup #%llu scene=0x%08X "
                                                             "id=%u\n",
                                                             static_cast<unsigned long long>(sOp18),
                                                             GPR_U32(ctx, 4), GPR_U32(ctx, 5));
                                            if (sOp18Prev != nullptr)
                                            {
                                                sOp18Prev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sMapPrev == nullptr && runtime.lookupFunction(0x0029CE60u) != nullptr)
            {
                sMapPrev = runtime.lookupFunction(0x0029CE60u);
                runtime.replaceFunction(0x0029CE60u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sMap;
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sMap <= 8u || (sMap % 100u) == 0u))
                                                std::fprintf(stderr, "[scenetest] MAP-STREAM #%llu a0=0x%08X a1=0x%08X\n",
                                                             static_cast<unsigned long long>(sMap), GPR_U32(ctx, 4),
                                                             GPR_U32(ctx, 5));
                                            if (sMapPrev != nullptr)
                                            {
                                                sMapPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
        }

        // What do the accepted TLPS chunks actually carry? Dump the header and the entry that owns them.
        if (runtime.lookupFunction(0x00108F50u) != nullptr)
        {
            static PS2Runtime::RecompiledFunction sAccPrev = runtime.lookupFunction(0x00108F50u);
            runtime.replaceFunction(0x00108F50u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                        static uint32_t accepts = 0u;
                                        ++accepts;
                                        if (env && accepts <= 6u)
                                        {
                                            const uint32_t a0 = GPR_U32(ctx, 4);
                                            const uint32_t a1 = GPR_U32(ctx, 5);
                                            const uint32_t a2 = GPR_U32(ctx, 6);
                                            char magic[5] = {0};
                                            for (uint32_t i = 0u; i < 4u; ++i)
                                                magic[i] = static_cast<char>(runtime->Load8(rdram, ctx, a1 + i) & 0xFFu);
                                            std::fprintf(stderr, "[scenetest] TLPS accept #%u arg0=0x%08X chunk=0x%08X size=%u "
                                                                 "magic='%s' head=",
                                                         accepts, a0, a1, a2, magic);
                                            for (uint32_t i = 0u; i < 16u; ++i)
                                                std::fprintf(stderr, "%02X",
                                                             runtime->Load8(rdram, ctx, a1 + i) & 0xFFu);
                                            std::fprintf(stderr, "\n");
                                        }
                                        if (sAccPrev != nullptr)
                                        {
                                            sAccPrev(rdram, ctx, runtime);
                                        }
                                    });
        }

        // Script-actor class: vtable 0x3D5030 (ctor FUN_0027c3f0, step FUN_0027d0f0 at +0x0C), constructed only
        // from FUN_0016cfe0. Map/field class: vtable 0x3D51A0, step FUN_0029cc60 at +0x1C, stream FUN_0029ce60 at
        // +0x2C. If the constructors/steppers never run, both classes simply do not exist at runtime.
        {
            static uint64_t sActorCtor = 0u;
            static uint64_t sActorCaller = 0u;
            static uint64_t sMapStep = 0u;
            static PS2Runtime::RecompiledFunction sActorCtorPrev = nullptr;
            static PS2Runtime::RecompiledFunction sActorCallerPrev = nullptr;
            static PS2Runtime::RecompiledFunction sMapStepPrev = nullptr;
            if (sActorCtorPrev == nullptr && runtime.lookupFunction(0x0027C3F0u) != nullptr)
            {
                sActorCtorPrev = runtime.lookupFunction(0x0027C3F0u);
                runtime.replaceFunction(0x0027C3F0u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sActorCtor;
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sActorCtor <= 5u || (sActorCtor % 100u) == 0u))
                                                std::fprintf(stderr,
                                                             "[scenetest] actorCtor #%llu this=0x%08X -> vptr "
                                                             "becomes 0x003D5030\n",
                                                             static_cast<unsigned long long>(sActorCtor),
                                                             GPR_U32(ctx, 4));
                                            if (sActorCtorPrev != nullptr)
                                            {
                                                sActorCtorPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sActorCallerPrev == nullptr && runtime.lookupFunction(0x0016CFE0u) != nullptr)
            {
                sActorCallerPrev = runtime.lookupFunction(0x0016CFE0u);
                runtime.replaceFunction(0x0016CFE0u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sActorCaller;
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sActorCaller <= 5u || (sActorCaller % 100u) == 0u))
                                                std::fprintf(stderr,
                                                             "[scenetest] actorCtorCaller #%llu a0=0x%08X "
                                                             "ctorCalls=%llu\n",
                                                             static_cast<unsigned long long>(sActorCaller),
                                                             GPR_U32(ctx, 4),
                                                             static_cast<unsigned long long>(sActorCtor));
                                            if (sActorCallerPrev != nullptr)
                                            {
                                                sActorCallerPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sMapStepPrev == nullptr && runtime.lookupFunction(0x0029CC60u) != nullptr)
            {
                sMapStepPrev = runtime.lookupFunction(0x0029CC60u);
                runtime.replaceFunction(0x0029CC60u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sMapStep;
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sMapStep <= 5u || (sMapStep % 100u) == 0u))
                                                std::fprintf(stderr, "[scenetest] mapStep #%llu self=0x%08X\n",
                                                             static_cast<unsigned long long>(sMapStep),
                                                             GPR_U32(ctx, 4));
                                            if (sMapStepPrev != nullptr)
                                            {
                                                sMapStepPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
        }

        // FUN_00169370 is the field/scene init: gated on the global byte at 0x3DB22C (cGpffff863c) it registers the
        // field-manager factory 0x168B40 via FUN_00165150. The factory FUN_00168B40 allocates 0x24 and calls the
        // ctor FUN_001681D0 (vtable 0x3D2580, loop at +0x0C). Instrument all three plus the gate byte.
        {
            static uint64_t sFieldInit = 0u;
            static uint64_t sRegister = 0u;
            static uint64_t sFactory = 0u;
            static PS2Runtime::RecompiledFunction sFieldInitPrev = nullptr;
            static PS2Runtime::RecompiledFunction sRegisterPrev = nullptr;
            static PS2Runtime::RecompiledFunction sFactoryPrev = nullptr;
            if (sFieldInitPrev == nullptr && runtime.lookupFunction(0x00169370u) != nullptr)
            {
                sFieldInitPrev = runtime.lookupFunction(0x00169370u);
                runtime.replaceFunction(0x00169370u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sFieldInit;
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sFieldInit <= 5u || (sFieldInit % 100u) == 0u))
                                                std::fprintf(stderr,
                                                             "[scenetest] fieldInit #%llu gate[0x3DB22C]=%u "
                                                             "registers=%llu factory=%llu\n",
                                                             static_cast<unsigned long long>(sFieldInit),
                                                             runtime->Load8(rdram, ctx, 0x003DB22Cu) & 0xFFu,
                                                             static_cast<unsigned long long>(sRegister),
                                                             static_cast<unsigned long long>(sFactory));
                                            if (sFieldInitPrev != nullptr)
                                            {
                                                sFieldInitPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sRegisterPrev == nullptr && runtime.lookupFunction(0x00165150u) != nullptr)
            {
                sRegisterPrev = runtime.lookupFunction(0x00165150u);
                runtime.replaceFunction(0x00165150u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sRegister;
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sRegister <= 12u || (sRegister % 100u) == 0u))
                                                std::fprintf(stderr,
                                                             "[scenetest] register #%llu fn=0x%08X a1=0x%08X\n",
                                                             static_cast<unsigned long long>(sRegister),
                                                             GPR_U32(ctx, 4), GPR_U32(ctx, 5));
                                            if (sRegisterPrev != nullptr)
                                            {
                                                sRegisterPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sFactoryPrev == nullptr && runtime.lookupFunction(0x00168B40u) != nullptr)
            {
                sFactoryPrev = runtime.lookupFunction(0x00168B40u);
                runtime.replaceFunction(0x00168B40u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sFactory;
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sFactory <= 5u || (sFactory % 100u) == 0u))
                                                std::fprintf(stderr,
                                                             "[scenetest] fieldFactory #%llu (will construct "
                                                             "vtable 0x3D2580)\n",
                                                             static_cast<unsigned long long>(sFactory));
                                            if (sFactoryPrev != nullptr)
                                            {
                                                sFactoryPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            std::fprintf(stderr, "[scenetest] fieldInit/register/factory probes installed (gate 0x3DB22C logged on call)\n");
        }

        // FUN_001ea850 is the manager factory: alloc 0x2c, FUN_001ea8f0(obj,a0,a1), store into uGpffff872c =
        // 0x3DB31C. That global is null for the entire run, which is why no vt+0x0C method is ever dispatched.
        // Its natural caller sits in the same 0x169xxx cluster as the field init: FUN_001696c0.
        {
            static uint64_t sMgrFactory = 0u;
            static uint64_t sMgrCaller = 0u;
            static uint64_t sMgrCtor = 0u;
            static PS2Runtime::RecompiledFunction sMgrFactoryPrev = nullptr;
            static PS2Runtime::RecompiledFunction sMgrCallerPrev = nullptr;
            static PS2Runtime::RecompiledFunction sMgrCtorPrev = nullptr;
            if (sMgrFactoryPrev == nullptr && runtime.lookupFunction(0x001EA850u) != nullptr)
            {
                sMgrFactoryPrev = runtime.lookupFunction(0x001EA850u);
                runtime.replaceFunction(0x001EA850u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sMgrFactory;
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sMgrFactory <= 8u || (sMgrFactory % 100u) == 0u))
                                                std::fprintf(stderr,
                                                             "[scenetest] mgrFactory #%llu a0=0x%08X a1=0x%08X\n",
                                                             static_cast<unsigned long long>(sMgrFactory),
                                                             GPR_U32(ctx, 4), GPR_U32(ctx, 5));
                                            if (sMgrFactoryPrev != nullptr)
                                            {
                                                sMgrFactoryPrev(rdram, ctx, runtime);
                                            }
                                            if (env && (sMgrFactory <= 8u || (sMgrFactory % 100u) == 0u))
                                                std::fprintf(stderr,
                                                             "[scenetest] mgrFactory #%llu -> global 0x3DB31C = "
                                                             "0x%08X\n",
                                                             static_cast<unsigned long long>(sMgrFactory),
                                                             runtime->Load32(rdram, ctx, 0x003DB31Cu));
                                        });
            }
            if (sMgrCallerPrev == nullptr && runtime.lookupFunction(0x001696C0u) != nullptr)
            {
                sMgrCallerPrev = runtime.lookupFunction(0x001696C0u);
                runtime.replaceFunction(0x001696C0u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sMgrCaller;
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sMgrCaller <= 8u || (sMgrCaller % 100u) == 0u))
                                                std::fprintf(stderr, "[scenetest] mgrCaller1696C0 #%llu a0=0x%08X\n",
                                                             static_cast<unsigned long long>(sMgrCaller),
                                                             GPR_U32(ctx, 4));
                                            if (sMgrCallerPrev != nullptr)
                                            {
                                                sMgrCallerPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sMgrCtorPrev == nullptr && runtime.lookupFunction(0x001EA8F0u) != nullptr)
            {
                sMgrCtorPrev = runtime.lookupFunction(0x001EA8F0u);
                runtime.replaceFunction(0x001EA8F0u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sMgrCtor;
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            if (env && (sMgrCtor <= 8u || (sMgrCtor % 100u) == 0u))
                                                std::fprintf(stderr, "[scenetest] mgrCtor #%llu this=0x%08X\n",
                                                             static_cast<unsigned long long>(sMgrCtor),
                                                             GPR_U32(ctx, 4));
                                            if (sMgrCtorPrev != nullptr)
                                            {
                                                sMgrCtorPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            std::fprintf(stderr, "[scenetest] manager probes installed\n");
        }

        // The manager is created at 0x63E290 and later the global 0x3DB31C is null again. Three writers clear it:
        // FUN_001ea800, FUN_001ea810, FUN_001ea8b0. Timestamp each so the create -> clear order is visible.
        {
            static PS2Runtime::RecompiledFunction sClearA = nullptr;
            static PS2Runtime::RecompiledFunction sClearB = nullptr;
            static PS2Runtime::RecompiledFunction sClearC = nullptr;
            if (sClearA == nullptr && runtime.lookupFunction(0x001EA800u) != nullptr)
            {
                sClearA = runtime.lookupFunction(0x001EA800u);
                runtime.replaceFunction(0x001EA800u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            logManagerClear("FUN_001ea800", runtime, rdram, ctx);
                                            if (sClearA != nullptr)
                                            {
                                                sClearA(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sClearB == nullptr && runtime.lookupFunction(0x001EA810u) != nullptr)
            {
                sClearB = runtime.lookupFunction(0x001EA810u);
                runtime.replaceFunction(0x001EA810u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            logManagerClear("FUN_001ea810", runtime, rdram, ctx);
                                            if (sClearB != nullptr)
                                            {
                                                sClearB(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sClearC == nullptr && runtime.lookupFunction(0x001EA8B0u) != nullptr)
            {
                sClearC = runtime.lookupFunction(0x001EA8B0u);
                runtime.replaceFunction(0x001EA8B0u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            logManagerClear("FUN_001ea8b0", runtime, rdram, ctx);
                                            if (sClearC != nullptr)
                                            {
                                                sClearC(rdram, ctx, runtime);
                                            }
                                        });
            }
            std::fprintf(stderr, "[scenetest] manager-clear probes installed\n");
        }

        // FUN_002055b0 is the scene driver (loader vt+0x4C). Its $ra at entry is the exact call site of the indirect
        // dispatch, and its return time tells us whether it is ever re-entered.
        if (runtime.lookupFunction(0x002055B0u) != nullptr)
        {
            static PS2Runtime::RecompiledFunction sDrvPrev = runtime.lookupFunction(0x002055B0u);
            runtime.replaceFunction(0x002055B0u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                        static uint32_t calls = 0u;
                                        static uint64_t t0 = 0u;
                                        const uint64_t now = GetTickCount64();
                                        if (t0 == 0u)
                                        {
                                            t0 = now;
                                        }
                                        ++calls;
                                        const uint32_t ra = GPR_U32(ctx, 31);
                                        const uint32_t a0 = GPR_U32(ctx, 4);
                                        const uint32_t vt = runtime->Load32(rdram, ctx, a0);
                                        if (env && calls <= 12u)
                                            std::fprintf(stderr,
                                                         "[scenetest] sceneDriver ENTER #%u t=%llums ra=0x%08X "
                                                         "self=0x%08X vt=0x%08X slot4C=0x%08X\n",
                                                         calls, static_cast<unsigned long long>(now - t0), ra, a0,
                                                         vt, runtime->Load32(rdram, ctx, vt + 0x4Cu));
                                        if (sDrvPrev != nullptr)
                                        {
                                            sDrvPrev(rdram, ctx, runtime);
                                        }
                                        if (env && calls <= 12u)
                                            std::fprintf(stderr,
                                                         "[scenetest] sceneDriver EXIT  #%u t=%llums "
                                                         "mgr=0x%08X\n",
                                                         calls,
                                                         static_cast<unsigned long long>(GetTickCount64() - t0),
                                                         runtime->Load32(rdram, ctx, 0x003DB31Cu));
                                    });
        }

        // Which of the manager's create/destroy call sites actually run? FUN_00366090, FUN_003367b0 and
        // FUN_00338800 appear in BOTH lists (they create and destroy), and FUN_00169850 destroys.
        {
            static uint64_t sA = 0u;
            static uint64_t sB = 0u;
            static uint64_t sC = 0u;
            static uint64_t sD = 0u;
            static PS2Runtime::RecompiledFunction sAPrev = nullptr;
            static PS2Runtime::RecompiledFunction sBPrev = nullptr;
            static PS2Runtime::RecompiledFunction sCPrev = nullptr;
            static PS2Runtime::RecompiledFunction sDPrev = nullptr;
            if (sAPrev == nullptr && runtime.lookupFunction(0x00366090u) != nullptr)
            {
                sAPrev = runtime.lookupFunction(0x00366090u);
                runtime.replaceFunction(0x00366090u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sA;
                                            logSceneSite("366090", static_cast<uint32_t>(sA), GPR_U32(ctx, 31),
                                                         GPR_U32(ctx, 4),
                                                         runtime->Load32(rdram, ctx, 0x003DB31Cu));
                                            if (sAPrev != nullptr)
                                            {
                                                sAPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sBPrev == nullptr && runtime.lookupFunction(0x003367B0u) != nullptr)
            {
                sBPrev = runtime.lookupFunction(0x003367B0u);
                runtime.replaceFunction(0x003367B0u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sB;
                                            logSceneSite("3367b0", static_cast<uint32_t>(sB), GPR_U32(ctx, 31),
                                                         GPR_U32(ctx, 4),
                                                         runtime->Load32(rdram, ctx, 0x003DB31Cu));
                                            if (sBPrev != nullptr)
                                            {
                                                sBPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sCPrev == nullptr && runtime.lookupFunction(0x00338800u) != nullptr)
            {
                sCPrev = runtime.lookupFunction(0x00338800u);
                runtime.replaceFunction(0x00338800u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sC;
                                            logSceneSite("338800", static_cast<uint32_t>(sC), GPR_U32(ctx, 31),
                                                         GPR_U32(ctx, 4),
                                                         runtime->Load32(rdram, ctx, 0x003DB31Cu));
                                            if (sCPrev != nullptr)
                                            {
                                                sCPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sDPrev == nullptr && runtime.lookupFunction(0x00169850u) != nullptr)
            {
                sDPrev = runtime.lookupFunction(0x00169850u);
                runtime.replaceFunction(0x00169850u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sD;
                                            logSceneSite("169850", static_cast<uint32_t>(sD), GPR_U32(ctx, 31),
                                                         GPR_U32(ctx, 4),
                                                         runtime->Load32(rdram, ctx, 0x003DB31Cu));
                                            if (sDPrev != nullptr)
                                            {
                                                sDPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            std::fprintf(stderr,
                         "[scenetest] create/destroy sites INSTALL: 366090=%s 3367b0=%s 338800=%s 169850=%s\n",
                         sAPrev != nullptr ? "ok" : "NULL", sBPrev != nullptr ? "ok" : "NULL",
                         sCPrev != nullptr ? "ok" : "NULL", sDPrev != nullptr ? "ok" : "NULL");
        }

        // CORRECTED vt+0x0C trace. The earlier version computed target as *(*(obj+0x10)+0x0C) but logged `vt` as
        // *(vptr) - the vtable's first slot, not its address - so every target read as 0. Compute the target from
        // vptr directly, and also log the task-list head (piGpffff8608 = 0x3DB1F8) that FUN_00165150 appends to.
        if (runtime.lookupFunction(0x00165400u) != nullptr)
        {
            static PS2Runtime::RecompiledFunction sDispPrev2 = runtime.lookupFunction(0x00165400u);
            runtime.replaceFunction(0x00165400u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                        static uint32_t calls = 0u;
                                        static uint64_t firstT = 0u;
                                        const uint64_t now = GetTickCount64();
                                        if (firstT == 0u)
                                        {
                                            firstT = now;
                                        }
                                        ++calls;
                                        const uint32_t obj = GPR_U32(ctx, 4);
                                        const uint32_t vptr = runtime->Load32(rdram, ctx, obj + 0x10u);
                                        const uint32_t target = runtime->Load32(rdram, ctx, vptr + 0xCu);
                                        if (env && calls <= 20u)
                                            std::fprintf(stderr,
                                                         "[scenetest] VT0C #%u t=%llums obj=0x%08X vptr(+10)=0x%08X "
                                                         "target(+0C)=0x%08X ra=0x%08X tasks=0x%08X mgr=0x%08X\n",
                                                         calls, static_cast<unsigned long long>(now - firstT), obj,
                                                         vptr, target, GPR_U32(ctx, 31),
                                                         runtime->Load32(rdram, ctx, 0x003DB1F8u),
                                                         runtime->Load32(rdram, ctx, 0x003DB31Cu));
                                        if (sDispPrev2 != nullptr)
                                        {
                                            sDispPrev2(rdram, ctx, runtime);
                                        }
                                    });
            std::fprintf(stderr, "[scenetest] VT0C probe installed (dispatcher 0x165400)\n");
        }
        else
        {
            std::fprintf(stderr, "[scenetest] VT0C probe NOT INSTALLED (0x165400 missing from table)\n");
        }

        // entry_00165210_0x165210 is the step-wrapper whose body calls FUN_00165400 at 0x165228 (ra=0x165230).
        // Probing its ENTRY (0x165210) captures the loop that dispatches it - the thing that runs only 4 times.
        if (runtime.lookupFunction(0x00165210u) != nullptr)
        {
            static PS2Runtime::RecompiledFunction sWrapPrev = runtime.lookupFunction(0x00165210u);
            runtime.replaceFunction(0x00165210u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                        static uint32_t calls = 0u;
                                        static uint64_t firstT = 0u;
                                        const uint64_t now = GetTickCount64();
                                        if (firstT == 0u)
                                        {
                                            firstT = now;
                                        }
                                        ++calls;
                                        const uint32_t a0 = GPR_U32(ctx, 4);
                                        const uint32_t inner = runtime->Load32(rdram, ctx, a0);
                                        if (env && calls <= 16u)
                                            std::fprintf(stderr,
                                                         "[scenetest] STEPWRAP #%u t=%llums a0=0x%08X *a0=0x%08X "
                                                         "ra=0x%08X tasks=0x%08X mgr=0x%08X\n",
                                                         calls, static_cast<unsigned long long>(now - firstT), a0,
                                                         inner, GPR_U32(ctx, 31),
                                                         runtime->Load32(rdram, ctx, 0x003DB1F8u),
                                                         runtime->Load32(rdram, ctx, 0x003DB31Cu));
                                        if (sWrapPrev != nullptr)
                                        {
                                            sWrapPrev(rdram, ctx, runtime);
                                        }
                                    });
            std::fprintf(stderr, "[scenetest] STEPWRAP probe installed (0x165210)\n");
        }
        else
        {
            std::fprintf(stderr, "[scenetest] STEPWRAP probe NOT INSTALLED (0x165210 missing)\n");
        }

        // FUN_00151e90 is the channel dispatcher that activates threads. Record which channels it is actually asked
        // to serve (first sighting of each) and a periodic census - if the loader's wait channel is absent from that
        // set, its thread can never be activated no matter what else is correct.
        if (runtime.lookupFunction(0x00151E90u) != nullptr)
        {
            static PS2Runtime::RecompiledFunction sDispPrev3 = runtime.lookupFunction(0x00151E90u);
            runtime.replaceFunction(0x00151E90u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                        static uint32_t seen[256] = {0};
                                        static uint32_t total = 0u;
                                        static uint64_t t0 = 0u;
                                        const uint64_t now = GetTickCount64();
                                        if (t0 == 0u)
                                        {
                                            t0 = now;
                                        }
                                        const uint32_t ch = GPR_U32(ctx, 4) & 0xFFu;
                                        ++total;
                                        {
                                            static const char *kT[10] = {"151e90[0]", "151e90[1]", "151e90[2]",
                                                                        "151e90[3]", "151e90[4]", "151e90[5]",
                                                                        "151e90[6]", "151e90[7]", "151e90[8]",
                                                                        "151e90[9]"};
                                            logLoaderTcb(ch < 10u ? kT[ch] : "151e90[?].pre", runtime, rdram, ctx);
                                        }
                                        if (env && seen[ch] == 0u)
                                        {
                                            seen[ch] = 1u;
                                            std::fprintf(stderr,
                                                         "[disp] FIRST channel=%u t=%llums | loaderTcb "
                                                         "state=%u chan=%u latch=%u\n",
                                                         ch, static_cast<unsigned long long>(now - t0),
                                                         runtime->Load8(rdram, ctx, 0x004079A0u + 0x1F0u) & 0xFFu,
                                                         runtime->Load8(rdram, ctx, 0x004079A0u + 0x1F1u) & 0xFFu,
                                                         runtime->Load8(rdram, ctx, 0x004079A0u + 0x1F3u) & 0xFFu);
                                        }
                                        if (env && (total % 3000u) == 0u)
                                        {
                                            std::fprintf(stderr, "[disp] total=%u channels:", total);
                                            for (int i = 0; i < 256; ++i)
                                            {
                                                if (seen[i] != 0u)
                                                {
                                                    std::fprintf(stderr, " %d", i);
                                                }
                                            }
                                            std::fprintf(stderr, " | loaderTcb state=%u chan=%u latch=%u\n",
                                                         runtime->Load8(rdram, ctx, 0x004079A0u + 0x1F0u) & 0xFFu,
                                                         runtime->Load8(rdram, ctx, 0x004079A0u + 0x1F1u) & 0xFFu,
                                                         runtime->Load8(rdram, ctx, 0x004079A0u + 0x1F3u) & 0xFFu);
                                        }
                                        if (sDispPrev3 != nullptr)
                                        {
                                            sDispPrev3(rdram, ctx, runtime);
                                        }
                                        {
                                            static const char *kT2[10] = {"151e90[0].post", "151e90[1].post",
                                                                          "151e90[2].post", "151e90[3].post",
                                                                          "151e90[4].post", "151e90[5].post",
                                                                          "151e90[6].post", "151e90[7].post",
                                                                          "151e90[8].post", "151e90[9].post"};
                                            logLoaderTcb(ch < 10u ? kT2[ch] : "151e90[?].post", runtime, rdram, ctx);
                                        }
                                    });
            std::fprintf(stderr, "[scenetest] dispatcher probe installed (0x151e90)\n");
        }
        else
        {
            std::fprintf(stderr, "[scenetest] dispatcher probe NOT INSTALLED (0x151e90 missing)\n");
        }

        // FUN_001520a0(id) returns *(u16*)(0x48F570 + id*2): the per-channel ENABLE flag. FUN_00151ff0(id) only
        // forwards to the dispatcher when this is non-zero, so a disabled channel makes the frame loop's
        // dispatch(7/9/8/6) a silent no-op and starves any thread waiting on it.
        if (runtime.lookupFunction(0x001520A0u) != nullptr)
        {
            static PS2Runtime::RecompiledFunction sEnablePrev = runtime.lookupFunction(0x001520A0u);
            runtime.replaceFunction(0x001520A0u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                        static uint32_t asked[256] = {0};
                                        static uint32_t total = 0u;
                                        const uint32_t id = GPR_U32(ctx, 4);
                                        ++total;
                                        if (sEnablePrev != nullptr)
                                        {
                                            sEnablePrev(rdram, ctx, runtime);
                                        }
                                        const uint32_t en = GPR_U32(ctx, 2) & 0xFFFFu;
                                        const uint32_t key = id & 0xFFu;
                                        if (env && asked[key] == 0u)
                                        {
                                            asked[key] = 1u;
                                            std::fprintf(stderr, "[enable] FIRST ask id=%u -> enabled=%u (total %u)\n",
                                                         id, en, total);
                                        }
                                        if (env && (total % 4000u) == 0u)
                                        {
                                            std::fprintf(stderr, "[enable] table 0x48F570:");
                                            for (uint32_t i = 0u; i < 16u; ++i)
                                                std::fprintf(stderr, " %u=%u", i,
                                                             runtime->Load16(rdram, ctx, 0x0048F570u + i * 2u) &
                                                                 0xFFFFu);
                                            std::fprintf(stderr, "\n");
                                        }
                                    });
            std::fprintf(stderr, "[scenetest] channel-enable probe installed (0x1520a0)\n");
        }
        else
        {
            std::fprintf(stderr, "[scenetest] channel-enable probe NOT INSTALLED (0x1520a0 missing)\n");
        }

        // FUN_00151ff0(id) is the request wrapper: it only dispatches when the enable table permits. Logging each id
        // with the caller's ra shows exactly which code asks for which channel, and how often the loader's channel (4)
        // is actually requested.
        if (runtime.lookupFunction(0x00151FF0u) != nullptr)
        {
            static PS2Runtime::RecompiledFunction sReqPrev = runtime.lookupFunction(0x00151FF0u);
            runtime.replaceFunction(0x00151FF0u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                        static uint32_t count[256] = {0};
                                        static uint32_t firstRa[256] = {0};
                                        static uint32_t firstT[256] = {0};
                                        static uint64_t t0 = 0u;
                                        const uint64_t now = GetTickCount64();
                                        if (t0 == 0u)
                                        {
                                            t0 = now;
                                        }
                                        const uint32_t id = GPR_U32(ctx, 4) & 0xFFu;
                                        const uint32_t en =
                                            runtime->Load16(rdram, ctx, 0x0048F570u + id * 2u) & 0xFFFFu;
                                        ++count[id];
                                        if (env && firstRa[id] == 0u)
                                        {
                                            firstRa[id] = GPR_U32(ctx, 31);
                                            firstT[id] = static_cast<uint32_t>(now - t0);
                                            std::fprintf(stderr,
                                                         "[req] FIRST id=%u enabled=%u ra=0x%08X t=%llums\n", id, en,
                                                         GPR_U32(ctx, 31),
                                                         static_cast<unsigned long long>(now - t0));
                                        }
                                        if (env && (count[id] % 500u) == 0u)
                                            std::fprintf(stderr,
                                                         "[req] id=%u count=%u enabled=%u firstRa=0x%08X "
                                                         "firstT=%ums\n",
                                                         id, count[id], en, firstRa[id], firstT[id]);
                                        if (sReqPrev != nullptr)
                                        {
                                            sReqPrev(rdram, ctx, runtime);
                                        }
                                    });
            std::fprintf(stderr, "[scenetest] channel-request probe installed (0x151ff0)\n");
        }
        else
        {
            std::fprintf(stderr, "[scenetest] channel-request probe NOT INSTALLED (0x151ff0 missing)\n");
        }

        // FUN_00165ad0's inner loop is the real main loop: each iteration dispatches channels 0/1/4 and ends with
        // lVar2 = FUN_00153180(); while (lVar2 == 0). Timing iterations and logging that predicate says whether the
        // loop exits after one pass (outer work is the pacer) or is genuinely slow (something inside blocks).
        {
            static PS2Runtime::RecompiledFunction sIterPrev = nullptr;
            static PS2Runtime::RecompiledFunction sPredPrev = nullptr;
            static uint64_t sIter = 0u;
            static uint64_t sPred = 0u;
            static uint64_t sT0 = 0u;
            static uint64_t sLastIter = 0u;
            if (sIterPrev == nullptr && runtime.lookupFunction(0x00152B70u) != nullptr)
            {
                sIterPrev = runtime.lookupFunction(0x00152B70u);
                runtime.replaceFunction(0x00152B70u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            const uint64_t now = GetTickCount64();
                                            if (sT0 == 0u)
                                            {
                                                sT0 = now;
                                            }
                                            const uint64_t dt = sLastIter == 0u ? 0u : now - sLastIter;
                                            sLastIter = now;
                                            ++sIter;
                                            if (env && (sIter <= 14u || (sIter % 20u) == 0u))
                                                std::fprintf(stderr,
                                                             "[mainloop] iter #%llu t=%llums dt=%llums "
                                                             "pred=%llu mgr=0x%08X\n",
                                                             static_cast<unsigned long long>(sIter),
                                                             static_cast<unsigned long long>(now - sT0),
                                                             static_cast<unsigned long long>(dt),
                                                             static_cast<unsigned long long>(sPred),
                                                             runtime->Load32(rdram, ctx, 0x003DB31Cu));
                                            if (sIterPrev != nullptr)
                                            {
                                                sIterPrev(rdram, ctx, runtime);
                                            }
                                        });
            }
            if (sPredPrev == nullptr && runtime.lookupFunction(0x00153180u) != nullptr)
            {
                sPredPrev = runtime.lookupFunction(0x00153180u);
                runtime.replaceFunction(0x00153180u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sPred;
                                            const uint64_t p0 = loopQpc();
                                            if (sPredPrev != nullptr)
                                            {
                                                sPredPrev(rdram, ctx, runtime);
                                            }
                                            const uint64_t predUs = (loopQpc() - p0) * 1000000ull / loopQpcFreq();
                                            if (predUs > g_maxUs)
                                            {
                                                g_maxUs = predUs;
                                                g_maxTag = "153180.pred";
                                            }
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            const uint64_t iterUs = g_iterStartQpc != 0u
                                                                       ? (loopQpc() - g_iterStartQpc) *
                                                                             1000000ull / loopQpcFreq()
                                                                       : 0ull;
                                            const uint64_t vbDelta = g_tolVBlankTicks.load() - g_iterVb0;
                                            if (env && (sPred <= 14u || (sPred % 10u) == 0u ||
                                                        iterUs >= 200000ull))
                                                std::fprintf(stderr,
                                                             "[mainloop] exitPred #%llu ret=0x%08X (%s) "
                                                             "iterUs=%llu sum=%llu max=%lluus@%s vblank=%llu\n",
                                                             static_cast<unsigned long long>(sPred),
                                                             GPR_U32(ctx, 2),
                                                             GPR_U32(ctx, 2) == 0u ? "continue loop"
                                                                                   : "EXIT inner loop",
                                                             static_cast<unsigned long long>(iterUs),
                                                             static_cast<unsigned long long>(g_iterSumUs),
                                                             static_cast<unsigned long long>(g_maxUs), g_maxTag,
                                                             static_cast<unsigned long long>(vbDelta));
                                            g_maxUs = 0u;
                                            g_maxTag = "-";
                                        });
            }
            std::fprintf(stderr, "[scenetest] main-loop probes installed (0x152b70 / 0x153180)\n");
        }

        // Bracket each scheduler helper with the TCB change-detector. logLoaderTcb only prints on change, so the tag
        // of each [tcb] line names the exact window in which the loader TCB's state byte changed.
        {
            struct HelperProbe
            {
                uint32_t addr;
                const char *tag;
                PS2Runtime::RecompiledFunction *prev;
            };
            static PS2Runtime::RecompiledFunction p52b70 = nullptr;
            static PS2Runtime::RecompiledFunction p516b0 = nullptr;
            static PS2Runtime::RecompiledFunction p51cf0 = nullptr;
            static PS2Runtime::RecompiledFunction p51e90 = nullptr;
            if (p52b70 == nullptr && runtime.lookupFunction(0x00152B70u) != nullptr)
            {
                p52b70 = runtime.lookupFunction(0x00152B70u);
                runtime.replaceFunction(0x00152B70u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            g_iterStartQpc = loopQpc();
                                            g_iterSumUs = 0u;
                                            g_iterVb0 = g_tolVBlankTicks.load();
                                            logVBlankGap("52b70");
                                            ++tol_state::g_mainLoopIters;
                                            // TOL_DUMP_RAM is driven from the main loop so it keeps firing in the
                                            // steady state; the microkernel switch-in probe that used to own it is
                                            // displaced by the resume probe.
                                            dumpRamIfDue(rdram, ctx, runtime);
                                            // TOL_AUTO_RESUME=<id>: the guest creates its graphics thread suspended
                                            // (FUN_00199538: CreateThread -> StartThread -> SetPriority -> Suspend) and
                                            // resumes it later from FUN_002062a0 -> ... -> FUN_00198b20, a chain this
                                            // port never reaches. Resuming it once after the third load unit tests
                                            // whether that resume is the only thing missing before the title content.
                                            if (const char *const resumeSpec = std::getenv("TOL_AUTO_RESUME"))
                                            {
                                                static bool sAutoResumed = false;
                                                static const int sAutoResumeId = std::atoi(resumeSpec);
                                                if (!sAutoResumed && sAutoResumeId > 0 && gFadeCalls >= 3u)
                                                {
                                                    sAutoResumed = true;
                                                    EeScheduler &sched = runtime->eeScheduler();
                                                    const int rcResume = sched.resumeThread(sAutoResumeId, false);
                                                    // The thread is Waiting(sleep) as well as suspended, so clearing
                                                    // the suspend bit alone leaves it parked. Deliver the wake too: the
                                                    // guest's own resume chain (FUN_002062a0 -> ... -> FUN_00198b20) does
                                                    // both within one frame in the emulator.
                                                    const int rcWake = sched.wakeupThread(sAutoResumeId, false);
                                                    std::fprintf(stderr,
                                                                 "[autoresume] units done (fades=%u) -> resumeThread(%d) rc=%d, "
                                                                 "wakeupThread(%d) rc=%d\n",
                                                                 static_cast<unsigned>(gFadeCalls), sAutoResumeId,
                                                                 rcResume, sAutoResumeId, rcWake);
                                                }
                                            }
                                            // TOL_CALL_PC=0xADDR[,a0]: invoke one guest function as a call from the
                                            // main loop, once, after the units. The emulator reaches FUN_002062a0 (slot
                                            // +2 of the 0x3D47D0 vtable) through the microkernel run loop; the port never
                                            // does. This tests whether that callback alone is the missing step.
                                            if (const char *const callSpec = std::getenv("TOL_CALL_PC"))
                                            {
                                                static bool sCalled = false;
                                                static const uint32_t sCallPc =
                                                    static_cast<uint32_t>(std::strtoul(callSpec, nullptr, 0));
                                                static const uint32_t sCallA0 = [] {
                                                    const char *const spec = std::getenv("TOL_CALL_PC");
                                                    const char *const comma = spec != nullptr ? std::strchr(spec, ',') : nullptr;
                                                    return comma != nullptr
                                                               ? static_cast<uint32_t>(std::strtoul(comma + 1, nullptr, 0))
                                                               : 0u;
                                                }();
                                                static const uint32_t sCallA1 = [] {
                                                    const char *const spec = std::getenv("TOL_CALL_PC");
                                                    const char *const c1 = spec != nullptr ? std::strchr(spec, ',') : nullptr;
                                                    const char *const c2 = c1 != nullptr ? std::strchr(c1 + 1, ',') : nullptr;
                                                    return c2 != nullptr
                                                               ? static_cast<uint32_t>(std::strtoul(c2 + 1, nullptr, 0))
                                                               : 0u;
                                                }();
                                                if (!sCalled && gFadeCalls >= 3u && sCallPc >= 0x00100000u)
                                                {
                                                    sCalled = true;
                                                    PS2Runtime::RecompiledFunction fn = runtime->lookupFunction(sCallPc);
                                                    std::fprintf(stderr,
                                                                 "[callpc] fades=%u -> 0x%08X a0=0x%08X a1=0x%08X fn=%p\n",
                                                                 static_cast<unsigned>(gFadeCalls), sCallPc, sCallA0,
                                                                 sCallA1, reinterpret_cast<void *>(fn));
                                                    if (fn != nullptr)
                                                    {
                                                        const uint32_t savedRa = GPR_U32(ctx, 31);
                                                        SET_GPR_U32(ctx, 4, sCallA0);
                                                        SET_GPR_U32(ctx, 5, sCallA1);
                                                        SET_GPR_U32(ctx, 31, 0u);
                                                        ctx->pc = sCallPc;
                                                        fn(rdram, ctx, runtime);
                                                        SET_GPR_U32(ctx, 31, savedRa);
                                                        std::fprintf(stderr, "[callpc] returned pc=0x%08X v0=0x%08X\n",
                                                                     ctx->pc, GPR_U32(ctx, 2));
                                                    }
                                                }
                                            }
                                            // SleepThread on EVERY iteration, so it depends on an external wake per
                                            // iteration; the port's guest never delivers one (0x394340 stays at 1 while
                                            // the emulator reaches 0x7864). Re-deliver the wake from here to test whether
                                            // that alone restarts the loop.
                                            if (const char *const wakeSpec = std::getenv("TOL_AUTO_WAKE"))
                                            {
                                                static const int sWakeId = std::atoi(wakeSpec);
                                                static const int sWakeEvery = [] {
                                                    const char *const spec = std::getenv("TOL_AUTO_WAKE");
                                                    const char *const comma = spec != nullptr ? std::strchr(spec, ',') : nullptr;
                                                    const int n = comma != nullptr ? std::atoi(comma + 1) : 1;
                                                    return n > 0 ? n : 1;
                                                }();
                                                static uint64_t sWakeTick = 0u;
                                                if (sWakeId > 0 && (sWakeTick++ % static_cast<uint64_t>(sWakeEvery)) == 0u)
                                                {
                                                    runtime->eeScheduler().wakeupThread(sWakeId, false);
                                                }
                                            }
                                            // TOL_POKE_ALIVE=1: keep TCB 4's +0x1AC (the microkernel's "keep the task
                                            // alive across a yield" flag) asserted. The port leaves it 0 and the
                                            // emulator has 1; with 0 the run loop does not carry the task over, so the
                                            // loader step restarts at 0x165220 instead of resuming at 0x2057C8.
                                            if (std::getenv("TOL_POKE_ALIVE") != nullptr)
                                            {
                                                runtime->Store32(rdram, ctx, 0x00407B4Cu, 1u);
                                            }
                                            // TOL_JOBFIX=1: the job table's entry 0 carries request id 0x0D in the
                                            // port and 0x0E in the emulator (session 187). The id is the routing key for
                                            // FUN_002DF590, and 0x0D sends the drawing task into FUN_002DF6D0 instead of
                                            // its poll path. Correct it as soon as it appears (one-shot, opt-in).
                                            if (std::getenv("TOL_JOBFIX") != nullptr)
                                            {
                                                static bool sJobFixed = false;
                                                if (!sJobFixed && runtime->Load8(rdram, ctx, 0x004E9146u) == 0x0Du)
                                                {
                                                    const char *const jobSpec = std::getenv("TOL_JOBFIX");
                                                    const int jobMode = jobSpec != nullptr ? std::atoi(jobSpec) : 1;
                                                    runtime->Store8(rdram, ctx, 0x004E9146u, 0x0Eu);
                                                    // Mode 2: also restore the rest of the entry to the emulator's
                                                    // idle state (session 189 measured at all six unit boundaries:
                                                    // port 1/FF0D0001/2/2000/1/623100 vs emulator
                                                    // 0/FF0E0000/2/0/0/623100). The port's entry is already consumed,
                                                    // so rewriting the id alone leaves the dispatcher looking at a
                                                    // finished request - that is why mode 1 alone produced no frame.
                                                    if (jobMode >= 2)
                                                    {
                                                        runtime->Store32(rdram, ctx, 0x004E9140u, 0u);
                                                        runtime->Store32(rdram, ctx, 0x004E9144u, 0xFF0E0000u);
                                                        runtime->Store32(rdram, ctx, 0x004E914Cu, 0u);
                                                        runtime->Store32(rdram, ctx, 0x004E9150u, 0u);
                                                    }
                                                    sJobFixed = true;
                                                    std::fprintf(stderr,
                                                                 "[jobfix] job[0] request id 0x0D -> 0x0E (mode %d%s)\n",
                                                                 jobMode, jobMode >= 2 ? ", full entry reset" : "");
                                                }
                                            }
                                            logLoaderTcb("52b70.pre", runtime, rdram, ctx);
                                            if (p52b70 != nullptr)
                                            {
                                                p52b70(rdram, ctx, runtime);
                                            }
                                            logLoaderTcb("52b70.post", runtime, rdram, ctx);
                                        });
            }
            if (p516b0 == nullptr && runtime.lookupFunction(0x001516B0u) != nullptr)
            {
                p516b0 = runtime.lookupFunction(0x001516B0u);
                runtime.replaceFunction(0x001516B0u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            logLoaderTcb("516b0.pre", runtime, rdram, ctx);
                                            const uint64_t t0 = loopQpc();
                                            if (p516b0 != nullptr)
                                            {
                                                p516b0(rdram, ctx, runtime);
                                            }
                                            const uint64_t us = (loopQpc() - t0) * 1000000ull / loopQpcFreq();
                                            g_iterSumUs += us;
                                            if (us > g_maxUs)
                                            {
                                                g_maxUs = us;
                                                g_maxTag = "516b0";
                                            }
                                            logLoaderTcb("516b0.post", runtime, rdram, ctx);
                                        });
            }
            if (p51cf0 == nullptr && runtime.lookupFunction(0x00151CF0u) != nullptr)
            {
                p51cf0 = runtime.lookupFunction(0x00151CF0u);
                runtime.replaceFunction(0x00151CF0u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            const uint32_t ra = GPR_U32(ctx, 31);
                                            logLoaderTcb("51cf0.pre [exit-thread]", runtime, rdram, ctx);
                                            if (p51cf0 != nullptr)
                                            {
                                                p51cf0(rdram, ctx, runtime);
                                            }
                                            static const bool env = std::getenv("TOL_TRACE_SCENE") != nullptr;
                                            static uint32_t n = 0u;
                                            ++n;
                                            if (env && n <= 12u)
                                                std::fprintf(stderr,
                                                             "[tcb] FUN_00151cf0 (thread exit) call #%u ra=0x%08X\n", n,
                                                             ra);
                                            logLoaderTcb("51cf0.post [exit-thread]", runtime, rdram, ctx);
                                        });
            }
            std::fprintf(stderr, "[scenetest] scheduler-helper brackets installed\n");
        }

        // Bracket the rest of FUN_00165ad0's inner loop in execution order. Together with the existing 52b70 and
        // 151e90[ch] brackets this covers every consecutive pair, so the tag under which the arming change first
        // appears identifies the call that performed it - and 'cur' shows which thread was running.
        installLoopBracket<0>(runtime, 0x001F96C0u, "1f96c0");
        installLoopBracket<1>(runtime, 0x0019A080u, "19a080");
        installLoopBracket<2>(runtime, 0x00153780u, "153780");
        installLoopBracket<3>(runtime, 0x00164D40u, "164d40");
        installLoopBracket<4>(runtime, 0x00139A20u, "139a20");
        // Close the 151e90.post -> 516b0 window: the wrapper and the three switch primitives it calls.
        installLoopBracket<5>(runtime, 0x00151FF0u, "151ff0");
        installLoopBracket<6>(runtime, 0x0015243Cu, "15243c.save");
        installLoopBracket<7>(runtime, 0x00152200u, "152200.switchin");
        installLoopBracket<8>(runtime, 0x0015253Cu, "15253c.post");
        installLoopBracket<9>(runtime, 0x001516B0u, "1516b0.entry");
        std::fprintf(stderr, "[scenetest] main-loop brackets installed\n");

        // FUN_00109108 is memset(a0=dst, a1=fill, a2=size). The event loop starves ~324ms at a time inside its
        // 32-byte block loop (pc=0x109144), so log the real sizes: 32 bytes/iteration means ~100MB per stall at
        // that duration, far more than the scheduler's own 0x7400+0x8400 init fills.
        if (runtime.lookupFunction(0x00109108u) != nullptr)
        {
            static PS2Runtime::RecompiledFunction sMemPrev = runtime.lookupFunction(0x00109108u);
            runtime.replaceFunction(0x00109108u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        const uint32_t dst = GPR_U32(ctx, 4);
                                        const uint32_t size = GPR_U32(ctx, 6);
                                        static const bool env = std::getenv("TOL_MEMSET") != nullptr;
                                        static uint64_t big = 0u, total = 0u;
                                        ++total;
                                        g_tolMemsetCalls.fetch_add(1u, std::memory_order_relaxed);
                                        g_tolMemsetBytes.fetch_add(size, std::memory_order_relaxed);
                                        if (size >= 0x1000u)
                                        {
                                            ++big;
                                            if (env && big <= 20u)
                                                std::fprintf(stderr,
                                                             "[memset] #%llu dst=0x%08X size=0x%X (%u) ra=0x%08X\n",
                                                             static_cast<unsigned long long>(big), dst, size, size,
                                                             GPR_U32(ctx, 31));
                                        }
                                        if (sMemPrev != nullptr)
                                        {
                                            sMemPrev(rdram, ctx, runtime);
                                        }
                                    });
            std::fprintf(stderr, "[scenetest] memset probe installed (0x109108)\n");
        }

        // Constructors of the two classes whose step methods are never dispatched. Install-verified so a zero count
        // is trustworthy (the earlier actorCtor measurement lacked that check).
        //   0x3D5030  script-VM class   : ctor FUN_0027c3f0, step +0x0C = FUN_0027d0f0
        //   0x3D51A0  map/field class   : ctor FUN_0029ca90, step +0x1C = FUN_0029cc60, stream +0x2C = FUN_0029ce60
        {
            static uint64_t sCtorVm = 0u;
            static uint64_t sCtorMap = 0u;
            static PS2Runtime::RecompiledFunction sCtorVmPrev = nullptr;
            static PS2Runtime::RecompiledFunction sCtorMapPrev = nullptr;
            static bool sVmOk = false;
            static bool sMapOk = false;
            if (!sVmOk && runtime.lookupFunction(0x0027C3F0u) != nullptr)
            {
                sCtorVmPrev = runtime.lookupFunction(0x0027C3F0u);
                runtime.replaceFunction(0x0027C3F0u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sCtorVm;
                                            static const bool env = std::getenv("TOL_CTOR") != nullptr;
                                            if (env && sCtorVm <= 5u)
                                                std::fprintf(stderr, "[ctor] scriptVM-class ctor #%llu this=0x%08X\n",
                                                             static_cast<unsigned long long>(sCtorVm), GPR_U32(ctx, 4));
                                            if (sCtorVmPrev != nullptr)
                                            {
                                                sCtorVmPrev(rdram, ctx, runtime);
                                            }
                                        });
                sVmOk = true;
            }
            if (!sMapOk && runtime.lookupFunction(0x0029CA90u) != nullptr)
            {
                sCtorMapPrev = runtime.lookupFunction(0x0029CA90u);
                runtime.replaceFunction(0x0029CA90u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sCtorMap;
                                            static const bool env = std::getenv("TOL_CTOR") != nullptr;
                                            if (env && sCtorMap <= 5u)
                                                std::fprintf(stderr, "[ctor] map-class ctor #%llu this=0x%08X\n",
                                                             static_cast<unsigned long long>(sCtorMap), GPR_U32(ctx, 4));
                                            if (sCtorMapPrev != nullptr)
                                            {
                                                sCtorMapPrev(rdram, ctx, runtime);
                                            }
                                        });
                sMapOk = true;
            }
            std::fprintf(stderr,
                         "[ctor] INSTALL scriptVM-ctor(0x27c3f0)=%s map-ctor(0x29ca90)=%s\n",
                         sVmOk ? "ok" : "NULL", sMapOk ? "ok" : "NULL");
        }

        // Verify the world-construction chain directly, install-verified. FUN_0012f2b0 constructs objects in place
        // (it calls the ctor `count` times), so FUN_002988a0 running would force 4 map-class ctor calls - it does not,
        // so probe the chain levels themselves.
        {
            static uint64_t sC988 = 0u, sC985 = 0u;
            static PS2Runtime::RecompiledFunction sP988 = nullptr, sP985 = nullptr;
            static bool sO988 = false, sO985 = false;
            if (!sO988 && runtime.lookupFunction(0x002988A0u) != nullptr)
            {
                sP988 = runtime.lookupFunction(0x002988A0u);
                runtime.replaceFunction(0x002988A0u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sC988;
                                            static const bool env = std::getenv("TOL_CTOR") != nullptr;
                                            if (env && sC988 <= 4u)
                                                std::fprintf(stderr, "[chain] FUN_002988a0 #%llu this=0x%08X\n",
                                                             static_cast<unsigned long long>(sC988), GPR_U32(ctx, 4));
                                            if (sP988 != nullptr)
                                            {
                                                sP988(rdram, ctx, runtime);
                                            }
                                        });
                sO988 = true;
            }
            if (!sO985 && runtime.lookupFunction(0x00298570u) != nullptr)
            {
                sP985 = runtime.lookupFunction(0x00298570u);
                runtime.replaceFunction(0x00298570u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sC985;
                                            static const bool env = std::getenv("TOL_CTOR") != nullptr;
                                            if (env && sC985 <= 4u)
                                                std::fprintf(stderr, "[chain] FUN_00298570 #%llu this=0x%08X\n",
                                                             static_cast<unsigned long long>(sC985), GPR_U32(ctx, 4));
                                            if (sP985 != nullptr)
                                            {
                                                sP985(rdram, ctx, runtime);
                                            }
                                        });
                sO985 = true;
            }
            std::fprintf(stderr, "[chain] INSTALL 0x2988a0=%s 0x298570=%s\n", sO988 ? "ok" : "NULL",
                         sO985 ? "ok" : "NULL");
        }

        // The last two links before the world containers. Install-verified, logging a0/ra. Note: these are only
        // interceptable via the dispatch table - a direct C++ call site would bypass a replaceFunction probe, so
        // each target's direct-call count was checked in the corpus (all zero for every function in this chain).
        {
            static uint64_t sC6650 = 0u, sC8350 = 0u;
            static PS2Runtime::RecompiledFunction sP6650 = nullptr, sP8350 = nullptr;
            static bool sO6650 = false, sO8350 = false;
            if (!sO6650 && runtime.lookupFunction(0x00336650u) != nullptr)
            {
                sP6650 = runtime.lookupFunction(0x00336650u);
                runtime.replaceFunction(0x00336650u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sC6650;
                                            static const bool env = std::getenv("TOL_CTOR") != nullptr;
                                            if (env && sC6650 <= 6u)
                                                std::fprintf(stderr, "[link] FUN_00336650 #%llu a0=0x%08X ra=0x%08X\n",
                                                             static_cast<unsigned long long>(sC6650), GPR_U32(ctx, 4),
                                                             GPR_U32(ctx, 31));
                                            if (sP6650 != nullptr)
                                            {
                                                sP6650(rdram, ctx, runtime);
                                            }
                                        });
                sO6650 = true;
            }
            if (!sO8350 && runtime.lookupFunction(0x00338350u) != nullptr)
            {
                sP8350 = runtime.lookupFunction(0x00338350u);
                runtime.replaceFunction(0x00338350u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sC8350;
                                            static const bool env = std::getenv("TOL_CTOR") != nullptr;
                                            if (env && sC8350 <= 6u)
                                                std::fprintf(stderr, "[link] FUN_00338350 #%llu a0=0x%08X ra=0x%08X\n",
                                                             static_cast<unsigned long long>(sC8350), GPR_U32(ctx, 4),
                                                             GPR_U32(ctx, 31));
                                            if (sP8350 != nullptr)
                                            {
                                                sP8350(rdram, ctx, runtime);
                                            }
                                        });
                sO8350 = true;
            }
            std::fprintf(stderr, "[link] INSTALL 0x336650=%s 0x338350=%s\n", sO6650 ? "ok" : "NULL",
                         sO8350 ? "ok" : "NULL");
        }

        // Constructors of the classes owning vtables 0x3D9340 and 0x3D9360 (found via data xrefs to the vtables).
        // Direct-call check: both have 0 direct-call sites in the corpus, so these probes intercept every call.
        {
            static uint64_t sC9340 = 0u, sC9360 = 0u;
            static PS2Runtime::RecompiledFunction sP9340 = nullptr, sP9360 = nullptr;
            static bool sO9340 = false, sO9360 = false;
            if (!sO9340 && runtime.lookupFunction(0x00335EC0u) != nullptr)
            {
                sP9340 = runtime.lookupFunction(0x00335EC0u);
                runtime.replaceFunction(0x00335EC0u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sC9340;
                                            static const bool env = std::getenv("TOL_CTOR") != nullptr;
                                            if (env && sC9340 <= 6u)
                                                std::fprintf(stderr, "[depthN] ctor 0x3D9340 #%llu this=0x%08X ra=0x%08X\n",
                                                             static_cast<unsigned long long>(sC9340), GPR_U32(ctx, 4),
                                                             GPR_U32(ctx, 31));
                                            if (sP9340 != nullptr)
                                            {
                                                sP9340(rdram, ctx, runtime);
                                            }
                                        });
                sO9340 = true;
            }
            if (!sO9360 && runtime.lookupFunction(0x00338200u) != nullptr)
            {
                sP9360 = runtime.lookupFunction(0x00338200u);
                runtime.replaceFunction(0x00338200u,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                            ++sC9360;
                                            static const bool env = std::getenv("TOL_CTOR") != nullptr;
                                            if (env && sC9360 <= 6u)
                                                std::fprintf(stderr, "[depthN] ctor 0x3D9360 #%llu this=0x%08X ra=0x%08X\n",
                                                             static_cast<unsigned long long>(sC9360), GPR_U32(ctx, 4),
                                                             GPR_U32(ctx, 31));
                                            if (sP9360 != nullptr)
                                            {
                                                sP9360(rdram, ctx, runtime);
                                            }
                                        });
                sO9360 = true;
            }
            std::fprintf(stderr, "[depthN] INSTALL 0x335ec0=%s 0x338200=%s\n", sO9340 ? "ok" : "NULL",
                         sO9360 ? "ok" : "NULL");
        }

        // THE LIVE SCENE PATH: app job state 1 -> FUN_00365700 -> 99-slot entry array (FUN_002e0880/002e08d0)
        // -> 0x27Axxx (FUN_0027a160 / FUN_0027ad40). All six targets have 0 direct-call sites (checked).
        {
            static uint64_t sSceneCalls = 0u, sCountCalls = 0u, sSlotCalls = 0u;
            static uint64_t sA160 = 0u, sAd40 = 0u, sStatusCalls = 0u;
            static uint64_t sOccupied = 0u, sFlagged = 0u, sLastCount = 0u;
            static uint32_t sLastSub = 0xFFFFFFFFu, sLastStatus = 0xFFFFFFFFu;
            static PS2Runtime::RecompiledFunction p1 = nullptr, p2 = nullptr, p3 = nullptr;
            static PS2Runtime::RecompiledFunction p4 = nullptr, p5 = nullptr, p6 = nullptr;
            static bool o1 = false, o2 = false, o3 = false, o4 = false, o5 = false, o6 = false;

            if (!o1 && runtime.lookupFunction(0x00365700u) != nullptr)
            {
                p1 = runtime.lookupFunction(0x00365700u);
                runtime.replaceFunction(0x00365700u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    ++sSceneCalls;
                    const uint32_t app = GPR_U32(ctx, 4);
                    const uint32_t sub = rt->Load32(rdram, ctx, app + 0x74u);
                    const uint32_t st = rt->Load32(rdram, ctx, app + 0x80u);
                    static const bool env = std::getenv("TOL_SCENE") != nullptr;
                    if (env && (sub != sLastSub || st != sLastStatus || sSceneCalls <= 4u))
                    {
                        sLastSub = sub;
                        sLastStatus = st;
                        std::fprintf(stderr,
                                     "[scene] FUN_00365700 #%llu app=0x%08X sub(+74)=%u status(+80)=0x%08X\n",
                                     static_cast<unsigned long long>(sSceneCalls), app, sub, st);
                    }
                    if (p1 != nullptr)
                    {
                        p1(rdram, ctx, rt);
                    }
                });
                o1 = true;
            }
            if (!o2 && runtime.lookupFunction(0x002E0880u) != nullptr)
            {
                p2 = runtime.lookupFunction(0x002E0880u);
                runtime.replaceFunction(0x002E0880u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    ++sCountCalls;
                    if (p2 != nullptr)
                    {
                        p2(rdram, ctx, rt);
                    }
                    const uint32_t n = GPR_U32(ctx, 2);
                    static const bool env = std::getenv("TOL_SCENE") != nullptr;
                    if (env && (n != sLastCount || sCountCalls <= 4u))
                    {
                        sLastCount = n;
                        std::fprintf(stderr, "[scene] entryCount FUN_002e0880 -> %u (#%llu)\n", n,
                                     static_cast<unsigned long long>(sCountCalls));
                    }
                });
                o2 = true;
            }
            if (!o3 && runtime.lookupFunction(0x002E08D0u) != nullptr)
            {
                p3 = runtime.lookupFunction(0x002E08D0u);
                runtime.replaceFunction(0x002E08D0u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    ++sSlotCalls;
                    const uint32_t idx = GPR_U32(ctx, 5);
                    if (p3 != nullptr)
                    {
                        p3(rdram, ctx, rt);
                    }
                    const uint32_t e = GPR_U32(ctx, 2);
                    if (e >= 0x00100000u && e + 8u < PS2_RAM_SIZE)
                    {
                        const uint32_t v0 = rt->Load16(rdram, ctx, e);
                        const uint32_t v1 = rt->Load16(rdram, ctx, e + 2u);
                        if ((int16_t)v0 > 0)
                        {
                            ++sOccupied;
                            if (v1 != 0u)
                            {
                                ++sFlagged;
                            }
                            static const bool env = std::getenv("TOL_SCENE") != nullptr;
                            static uint64_t shown = 0u;
                            if (env && shown < 12u)
                            {
                                ++shown;
                                std::fprintf(stderr, "[scene] slot i=%u ptr=0x%08X v0=%d v1=%u\n", idx, e,
                                             (int)(int16_t)v0, v1);
                            }
                        }
                    }
                });
                o3 = true;
            }
            if (!o4 && runtime.lookupFunction(0x0027A160u) != nullptr)
            {
                p4 = runtime.lookupFunction(0x0027A160u);
                runtime.replaceFunction(0x0027A160u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    ++sA160;
                    static const bool env = std::getenv("TOL_SCENE") != nullptr;
                    if (env && sA160 <= 8u)
                        std::fprintf(stderr, "[scene] FUN_0027a160 #%llu a0=0x%08X\n",
                                     static_cast<unsigned long long>(sA160), GPR_U32(ctx, 4));
                    if (p4 != nullptr)
                    {
                        p4(rdram, ctx, rt);
                    }
                });
                o4 = true;
            }
            if (!o5 && runtime.lookupFunction(0x0027AD40u) != nullptr)
            {
                p5 = runtime.lookupFunction(0x0027AD40u);
                runtime.replaceFunction(0x0027AD40u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    ++sAd40;
                    if (p5 != nullptr)
                    {
                        p5(rdram, ctx, rt);
                    }
                });
                o5 = true;
            }
            if (!o6 && runtime.lookupFunction(0x00153120u) != nullptr)
            {
                p6 = runtime.lookupFunction(0x00153120u);
                runtime.replaceFunction(0x00153120u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    ++sStatusCalls;
                    if (p6 != nullptr)
                    {
                        p6(rdram, ctx, rt);
                    }
                    static const bool env = std::getenv("TOL_SCENE") != nullptr;
                    static uint32_t lastRet = 0xDEADBEEFu;
                    const uint32_t ret = GPR_U32(ctx, 2);
                    if (env && (ret != lastRet))
                    {
                        lastRet = ret;
                        std::fprintf(stderr, "[scene] status FUN_00153120 -> 0x%08X (#%llu)\n", ret,
                                     static_cast<unsigned long long>(sStatusCalls));
                    }
                });
                o6 = true;
            }
            std::fprintf(stderr,
                         "[scene] INSTALL 365700=%s e0880=%s e08d0=%s 27a160=%s 27ad40=%s 153120=%s\n",
                         o1 ? "ok" : "NULL", o2 ? "ok" : "NULL", o3 ? "ok" : "NULL", o4 ? "ok" : "NULL",
                         o5 ? "ok" : "NULL", o6 ? "ok" : "NULL");
        }

        // The stage-load failure chain: FUN_002e0950 -> FUN_002df460 -> FUN_00233e50 -> FUN_00233fc0 ->
        // FUN_00126248(1,0,&status). Decide between "no I/O completion at all" (ram0x00388d30 == 0 -> returns -1)
        // and "I/O completed with error" (returns 1, *param_3 = uRam003e7300 == -1).
        {
            static uint64_t sIo = 0u;
            static PS2Runtime::RecompiledFunction sIoPrev = nullptr;
            static bool sIoOk = false;
            if (!sIoOk && runtime.lookupFunction(0x00126248u) != nullptr)
            {
                sIoPrev = runtime.lookupFunction(0x00126248u);
                runtime.replaceFunction(0x00126248u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    ++sIo;
                    const uint32_t a0 = GPR_U32(ctx, 4);
                    const uint32_t a2 = GPR_U32(ctx, 6);
                    const uint32_t ctr = rt->Load32(rdram, ctx, 0x00388D30u);
                    const uint32_t code = rt->Load32(rdram, ctx, 0x003E7300u);
                    if (sIoPrev != nullptr)
                    {
                        sIoPrev(rdram, ctx, rt);
                    }
                    const uint32_t ret = GPR_U32(ctx, 2);
                    static const bool env = std::getenv("TOL_IO") != nullptr;
                    static uint64_t shown = 0u;
                    if (env && shown < 14u)
                    {
                        ++shown;
                        uint32_t st = 0xDEADBEEFu;
                        if (a2 >= 0x00100000u)
                        {
                            st = rt->Load32(rdram, ctx, a2);
                        }
                        std::fprintf(stderr,
                                     "[io] FUN_00126248 #%llu a0=%u ret=%u counter(0x388D30)=%u code(0x3E7300)=0x%08X "
                                     "statusOut=0x%08X\n",
                                     static_cast<unsigned long long>(sIo), a0, ret, ctr, code, st);
                    }
                });
                sIoOk = true;
            }
            std::fprintf(stderr, "[io] INSTALL 0x126248=%s\n", sIoOk ? "ok" : "NULL");
        }

        // Does the stage definition actually arrive? FUN_00233bf0 -> FUN_00126558(part,0,info,0,99, part*0x18C0+0x4D41C0)
        // reads up to 99 entries into the destination buffer, and its return value is used as the entry COUNT.
        {
            static uint64_t sRd = 0u;
            static PS2Runtime::RecompiledFunction sRdPrev = nullptr;
            static bool sRdOk = false;
            if (!sRdOk && runtime.lookupFunction(0x00126558u) != nullptr)
            {
                sRdPrev = runtime.lookupFunction(0x00126558u);
                runtime.replaceFunction(0x00126558u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    ++sRd;
                    const uint32_t part = GPR_U32(ctx, 4);
                    const uint32_t pathPtr = GPR_U32(ctx, 6);
                    const uint32_t dest = GPR_U32(ctx, 9);
                    const uint32_t n = GPR_U32(ctx, 8);
                    if (sRdPrev != nullptr)
                    {
                        sRdPrev(rdram, ctx, rt);
                    }
                    const uint32_t ret = GPR_U32(ctx, 2);
                    static const bool env = std::getenv("TOL_STAGE") != nullptr;
                    if (env && sRd <= 8u)
                    {
                        char path[80] = {0};
                        for (uint32_t i = 0u; i < 79u; ++i)
                        {
                            const uint8_t c = rt->Load8(rdram, ctx, pathPtr + i) & 0xFFu;
                            path[i] = static_cast<char>(c);
                            if (c == 0u)
                            {
                                break;
                            }
                        }
                        std::fprintf(stderr, "[stage] read #%llu part=%u path=\"%s\" dest=0x%08X n=%u ret=%u\n",
                                     static_cast<unsigned long long>(sRd), part, path, dest, n, ret);
                    }
                });
                sRdOk = true;
            }
            std::fprintf(stderr, "[stage] INSTALL 0x126558=%s\n", sRdOk ? "ok" : "NULL");
        }

        std::fprintf(stderr, "[scene] install: 232190=%s 285E80=%s 2321B0=%s\n",
                     runtime.lookupFunction(0x00232190u) != nullptr ? "ok" : "NULL",
                     runtime.lookupFunction(0x00285E80u) != nullptr ? "ok" : "NULL",
                     runtime.lookupFunction(0x002321B0u) != nullptr ? "ok" : "NULL");
        if (runtime.lookupFunction(0x00232190u) != nullptr)
        {
            gSceneA = runtime.lookupFunction(0x00232190u);
            runtime.replaceFunction(0x00232190u, &sceneAProbe);
        }
        if (runtime.lookupFunction(0x00285E80u) != nullptr)
        {
            gSceneB = runtime.lookupFunction(0x00285E80u);
            runtime.replaceFunction(0x00285E80u, &sceneBProbe);
        }
        if (runtime.lookupFunction(0x002321B0u) != nullptr)
        {
            gSceneC = runtime.lookupFunction(0x002321B0u);
            runtime.replaceFunction(0x002321B0u, &sceneCProbe);
        }
    }

    // 0x204380 is the fade-in loop condition (`lui v0,0x3F80; mtc1; c.lt.s f20,f0; bc1t body`). The loader TCB
    // parks here forever on the second fade, so sample the live FPU accumulator f20 next to the overlay's stored
    // alpha: a stuck f20 means the accumulator does not survive the 0x15231C yield, an advancing f20 with a
    // looping branch means c.lt.s mis-evaluates.
    void fadeLoopProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sHits = 0u;
        ++sHits;
        if (sEnv && (sHits <= 30u || (sHits % 20u) == 0u))
        {
            const uint32_t loader = 0x0063D890u;
            const uint32_t overlay = runtime->Load32(rdram, ctx, loader + 0x20u);
            float alpha = -1.0f;
            if (overlay >= 0x00100000u && overlay + 0x60u < PS2_RAM_SIZE)
            {
                const uint32_t bits = runtime->Load32(rdram, ctx, overlay + 0x5Cu);
                std::memcpy(&alpha, &bits, sizeof(alpha));
            }
            std::fprintf(stderr, "[fadef20] #%u f20=%.4f alpha(+5C)=%.4f overlay=0x%08X\n", sHits,
                         static_cast<double>(ctx->f[20]), static_cast<double>(alpha), overlay);
        }
        if (gFadeLoopPrev != nullptr)
        {
            gFadeLoopPrev(rdram, ctx, runtime);
        }
    }

    // The game's own cooperative context switch (0x15231C): it saves the current register set into a context
    // block and `jr`s into the next software thread's saved $ra. Every `yield` in the loader/unit code is this
    // function. A boot that stops advancing while the kernel threads wait is therefore either "the switch never
    // comes back to this thread" or "it switched to a thread that never yields back"; this probe names the
    // call site of every switch. Env: TOL_TRACE_YIELD.
    PS2Runtime::RecompiledFunction gYieldTracePrev = nullptr;

    // Thread -> context-block map. Every yield saves the caller's registers into the block
    // *(0x48F590 + idx*stride + off) and then jr's to that block's saved +0x1A8, so the (caller $ra, idx,
    // block) triple identifies "which thread uses which context". Printing only when a triple is NEW, and
    // flagging when an already-seen $ra resolves to a DIFFERENT block, catches both a collision (two $ras,
    // one block) and a slot migration (one $ra, two blocks).
    void ctxMapSample(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        if (!sEnv)
            return;
        const uint32_t ra = GPR_U32(ctx, 31);
        const uint32_t idx = runtime->Load32(rdram, ctx, 0x003DB1A0u);
        const uint32_t stride = runtime->Load32(rdram, ctx, 0x003DB1B0u);
        const uint32_t off = runtime->Load32(rdram, ctx, 0x003DB1C0u);
        const uint32_t cur = runtime->Load32(rdram, ctx, 0x003DB198u);
        const uint32_t slotAddr = 0x0048F590u + idx * stride + off;
        uint32_t ptr = 0u;
        if (slotAddr + 4u < PS2_RAM_SIZE)
            ptr = runtime->Load32(rdram, ctx, slotAddr);
        static uint32_t sRa[16] = {}, sIdx[16] = {}, sPtr[16] = {};
        static int sN = 0;
        for (int i = 0; i < sN; ++i)
        {
            if (sRa[i] == ra)
            {
                if (sPtr[i] != ptr || sIdx[i] != idx)
                {
                    std::fprintf(stderr,
                                 "[ctxmap] MOVE  ra=0x%08X idx %u->%u ptr 0x%08X->0x%08X curTcb=0x%08X off=0x%X\n", ra,
                                 sIdx[i], idx, sPtr[i], ptr, cur, off);
                    sIdx[i] = idx;
                    sPtr[i] = ptr;
                }
                return;
            }
        }
        if (sN < 16)
        {
            sRa[sN] = ra;
            sIdx[sN] = idx;
            sPtr[sN] = ptr;
            ++sN;
            std::fprintf(stderr, "[ctxmap] NEW   ra=0x%08X idx=%u stride=0x%X off=0x%X slot=0x%08X ptr=0x%08X curTcb=0x%08X\n",
                         ra, idx, stride, off, slotAddr, ptr, cur);
            // Two different callers on one block: name it immediately.
            for (int i = 0; i < sN - 1; ++i)
            {
                if (sPtr[i] == ptr && sRa[i] != ra)
                    std::fprintf(stderr, "[ctxmap] COLLISION ra=0x%08X and ra=0x%08X share block 0x%08X\n", sRa[i], ra,
                                 ptr);
            }
        }
    }

    // Every FUN_0015231C yield whose running TCB is the fade/app-job thread 0x4079A0: the caller's $ra (which
    // the yield stores into TCB+0x1B4) and the +0x1B4 value that is still there, so the exact moment the resume
    // point leaves the fade loop is visible. The running TCB is what the dispatcher stored in its slot.
    void fadeYieldSample(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr ||
                                 std::getenv("TOL_TRACE_FADEYIELD") != nullptr;
        if (!sEnv)
            return;
        const uint32_t idx = runtime->Load32(rdram, ctx, 0x003DB1A0u);
        const uint32_t stride = runtime->Load32(rdram, ctx, 0x003DB1B0u);
        const uint32_t slot = 0x0048F750u + idx * stride;
        const uint32_t run = (slot + 4u < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, slot) : 0u;
        // Filter on the caller: any yield whose $ra is inside FUN_00204240 (the card entry, whose fade/hold
        // loops are the only yields in that range). run names the TCB that is actually yielding.
        const uint32_t ra = GPR_U32(ctx, 31);
        if (ra < 0x00204240u || ra > 0x00204440u)
            return;
        static uint64_t sN = 0u;
        static uint64_t sLastTick = 0u;
        static auto sLastWall = std::chrono::steady_clock::now();
        ++sN;
        const auto now = std::chrono::steady_clock::now();
        const double wallMs = std::chrono::duration<double, std::milli>(now - sLastWall).count();
        sLastWall = now;
        const uint64_t tick = runtime->eeScheduler().currentVSyncTick();
        const uint64_t dTick = sN == 1u ? 0u : tick - sLastTick;
        sLastTick = tick;
        if (sN <= 800u)
        {
            std::fprintf(stderr,
                         "[fadeyield] #%llu ra=0x%08X run=0x%08X status=%u sp=0x%08X tick=%llu dTick=%llu "
                         "wall=%.1fms alpha=%.3f\n",
                         static_cast<unsigned long long>(sN), ra, run,
                         runtime->Load8(rdram, ctx, 0x00407B92u), GPR_U32(ctx, 29),
                         static_cast<unsigned long long>(tick), static_cast<unsigned long long>(dTick), wallMs,
                         [&] {
                             const uint32_t sprite = runtime->Load32(rdram, ctx, 0x0063D890u + 0x20u);
                             if (sprite < 0x00100000u || sprite + 0x60u >= PS2_RAM_SIZE)
                                 return 0.0f;
                             const uint32_t bits = runtime->Load32(rdram, ctx, sprite + 0x5Cu);
                             float value = 0.0f;
                             std::memcpy(&value, &bits, 4u);
                             return value;
                         }());
        }
    }
    void modeChangeSample(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx);

    void yieldTraceProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        static uint64_t sCalls = 0u;
        ++sCalls;
        // Every switch, not just the sampled ones: the collapse we are chasing happens at a specific yield.
        ctxMapSample(runtime, rdram, ctx);
        fadeYieldSample(runtime, rdram, ctx);
        modeChangeSample(runtime, rdram, ctx);
        if (sEnv && (sCalls <= 60u || (sCalls % 200u) == 0u))
        {
            // Cost of the turn that just ended: wall, emulated EE cycles and guest transfers since the
            // previous switch. One thread whose turn dwarfs the others names the work that must be cut.
            static auto sLastWall = std::chrono::steady_clock::now();
            static uint64_t sLastCycles = 0u;
            static uint64_t sLastTransfers = 0u;
            const auto now = std::chrono::steady_clock::now();
            const uint64_t cycles = runtime->eeScheduler().eeCycle();
            const uint64_t transfers = g_tolGuestTransfers;
            const double wallMs = std::chrono::duration<double, std::milli>(now - sLastWall).count();
            const double cycMs = static_cast<double>(cycles - sLastCycles) / 294912.0;
            sLastWall = now;
            sLastCycles = cycles;
            sLastTransfers = transfers;
            std::fprintf(stderr,
                         "[yield] #%llu ra=0x%08X sp=0x%08X wall=%.1fms guestCyc=%.1fms transfers=+%llu\n",
                         static_cast<unsigned long long>(sCalls), GPR_U32(ctx, 31), GPR_U32(ctx, 29), wallMs, cycMs,
                         static_cast<unsigned long long>(transfers - sLastTransfers));
            // The switch target: FUN_0015231C saves the current registers into the context block at
            // *(0x48F590 + idx*stride + off) (Ghidra: puVar1 = *(u32**)(iVar2 + 0x48f590 + iRam003db1c0),
            // iVar2 = *(0x3db1a0) * *(0x3db1b0)) and then jr's to that block's +0x1A8. Two threads that
            // resolve to the same block resume each other's $ra forever, which is exactly the observed
            // signature (a live, ready thread that is never dispatched again).
            ctxMapSample(runtime, rdram, ctx);
        fadeYieldSample(runtime, rdram, ctx);
            const uint32_t tcb = 0x004079A0u;
            std::fprintf(stderr,
                         "[gtcb] 0x4079A0 +1AC=%u +1F0=%u +1F1=%u +1F2=%u +1F3=%u links=%08X/%08X self=%08X "
                         "ready[0..3]=%u,%u,%u,%u\n",
                         runtime->Load32(rdram, ctx, tcb + 0x1ACu), runtime->Load8(rdram, ctx, tcb + 0x1F0u),
                         runtime->Load8(rdram, ctx, tcb + 0x1F1u), runtime->Load8(rdram, ctx, tcb + 0x1F2u),
                         runtime->Load8(rdram, ctx, tcb + 0x1F3u), runtime->Load32(rdram, ctx, tcb + 0x1F8u),
                         runtime->Load32(rdram, ctx, tcb + 0x1FCu), runtime->Load32(rdram, ctx, tcb + 0x200u),
                         runtime->Load16(rdram, ctx, 0x0048F570u), runtime->Load16(rdram, ctx, 0x0048F572u),
                         runtime->Load16(rdram, ctx, 0x0048F574u), runtime->Load16(rdram, ctx, 0x0048F576u));
            // Is 0x4079A0 still reachable from the run queue? Print every known TCB's state and links, so an
            // orphaned node (some other TCB's next no longer pointing at it) is visible.
            static const uint32_t kTcbs[6] = {0x00407160u, 0x00407370u, 0x00407580u,
                                              0x00407790u, 0x004079A0u, 0x00407BB0u};
            std::fprintf(stderr, "[gchain]");
            for (uint32_t t = 0u; t < 6u; ++t)
            {
                std::fprintf(stderr, " %08X:st%u/p%u/n%08X/pv%08X", kTcbs[t],
                             runtime->Load8(rdram, ctx, kTcbs[t] + 0x1F0u),
                             runtime->Load8(rdram, ctx, kTcbs[t] + 0x1F1u),
                             runtime->Load32(rdram, ctx, kTcbs[t] + 0x1FCu),
                             runtime->Load32(rdram, ctx, kTcbs[t] + 0x1F8u));
            }
            std::fprintf(stderr, "\n");
        }
        if (gYieldTracePrev != nullptr)
        {
            gYieldTracePrev(rdram, ctx, runtime);
        }
    }

    // 0x2043F0 is the instruction after the post-fade yield in FUN_00204240 (the port parks here). Counting
    // entries says whether the loader thread ever gets the CPU back. Env: TOL_TRACE_YIELD.
    PS2Runtime::RecompiledFunction gUnitWaitPrev = nullptr;

    void unitWaitResumeProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        static uint64_t sEntries = 0u;
        ++sEntries;
        if (sEnv && (sEntries <= 200u || (sEntries % 500u) == 0u))
        {
            const uint32_t loader = GPR_U32(ctx, 17);
            const uint32_t mode = runtime->Load32(rdram, ctx, loader + 0x14u);
            // Which green thread is this, and is it still alive? The run loop deletes a thread whose
            // +0x1AC is zero, so the TCB fields at the last resume say whether it died or was starved.
            const uint32_t curTcb = runtime->Load32(rdram, ctx, 0x003DB198u);
            uint32_t tcbState = 0u, tcbAlive = 0u, tcbPrio = 0u, tcbResume = 0u;
            if (curTcb >= 0x00407160u && curTcb + 0x210u <= 0x00407E00u)
            {
                tcbState = runtime->Load8(rdram, ctx, curTcb + 0x1F0u);
                tcbPrio = runtime->Load8(rdram, ctx, curTcb + 0x1F1u);
                tcbAlive = runtime->Load32(rdram, ctx, curTcb + 0x1ACu);
                tcbResume = runtime->Load32(rdram, ctx, curTcb + 0x1B4u);
            }
            // Full 128-bit $s0: the loop's exit test is `sltiu $v0,$s0,0x5A` on the 64-bit register, so a
            // stale upper lane would make the compare false at s0 = 64 and leave the loop early.
            uint32_t lanes[4] = {0u, 0u, 0u, 0u};
            _mm_storeu_si128(reinterpret_cast<__m128i *>(lanes), ctx->r[16]);
            const uint64_t s0u64 = (static_cast<uint64_t>(lanes[1]) << 32) | lanes[0];
            std::fprintf(stderr,
                         "[unitwait] resume #%llu s0=%u lanes=%08X,%08X,%08X,%08X sltiu64=%u loader=0x%08X mode=%u "
                         "status=%u | tcb=0x%08X st=%u prio=%u alive=%u resume=0x%08X\n",
                         static_cast<unsigned long long>(sEntries), GPR_U32(ctx, 16), lanes[0], lanes[1], lanes[2],
                         lanes[3], static_cast<unsigned>(s0u64 < 90u), loader, mode,
                         runtime->Load8(rdram, ctx, 0x00407B92u), curTcb, tcbState, tcbPrio, tcbAlive, tcbResume);
        }
        if (gUnitWaitPrev != nullptr)
        {
            gUnitWaitPrev(rdram, ctx, runtime);
        }
    }

    // Per-callee timing inside the GS worker's turn (FUN_001F8000): which call eats the ~80 ms the turn costs.
    // Env: TOL_TRACE_GSSTATUS.
    struct TolProcTimer
    {
        const char *name;
        PS2Runtime::RecompiledFunction prev;
        unsigned long long calls;
        double totalMs;
        double maxMs;
    };

    static TolProcTimer gTimerPad = {"1F7F30", nullptr, 0u, 0.0, 0.0};
    static TolProcTimer gTimerSvc = {"152940", nullptr, 0u, 0.0, 0.0};
    static TolProcTimer gTimerDraw = {"1F7A30", nullptr, 0u, 0.0, 0.0};
    static TolProcTimer gTimerAsk = {"281490", nullptr, 0u, 0.0, 0.0};

    void timedCall(TolProcTimer *t, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const auto t0 = std::chrono::steady_clock::now();
        if (t->prev != nullptr)
        {
            t->prev(rdram, ctx, runtime);
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ++t->calls;
        t->totalMs += ms;
        if (ms > t->maxMs)
        {
            t->maxMs = ms;
        }
        if (t->calls <= 3u || (t->calls % 200u) == 0u)
        {
            std::fprintf(stderr, "[proctime] %s calls=%llu avg=%.2fms max=%.2fms\n", t->name, t->calls,
                         t->totalMs / static_cast<double>(t->calls), t->maxMs);
        }
    }

    void timedPadProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        timedCall(&gTimerPad, rdram, ctx, runtime);
    }
    void timedSvcProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        timedCall(&gTimerSvc, rdram, ctx, runtime);
    }
    void timedDrawProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        timedCall(&gTimerDraw, rdram, ctx, runtime);
    }
    void timedAskProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        timedCall(&gTimerAsk, rdram, ctx, runtime);
    }

    // Time it: if it dominates the turn, the cost is in the graphics library's flush, not in the poll above.
    PS2Runtime::RecompiledFunction gGsFlushPrev = nullptr;

    void gsFlushProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_GSSTATUS") != nullptr;
        static uint64_t sCalls = 0u;
        static double sTotalMs = 0.0;
        static double sMaxMs = 0.0;
        const auto t0 = std::chrono::steady_clock::now();
        if (gGsFlushPrev != nullptr)
        {
            gGsFlushPrev(rdram, ctx, runtime);
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ++sCalls;
        sTotalMs += ms;
        if (ms > sMaxMs)
        {
            sMaxMs = ms;
        }
        if (sEnv && (sCalls <= 5u || (sCalls % 100u) == 0u))
        {
            std::fprintf(stderr, "[gsflush] calls=%llu total=%.1fms avg=%.2fms max=%.2fms ra=0x%08X\n",
                         static_cast<unsigned long long>(sCalls), sTotalMs, sTotalMs / static_cast<double>(sCalls),
                         sMaxMs, GPR_U32(ctx, 31));
        }
    }
    // submits anything, so the number of iterations of that wait is what a worker turn costs. Env:
    // TOL_TRACE_GSSTATUS. Prints the poll count and the value it returns, per 500 polls.
    PS2Runtime::RecompiledFunction gGsStatusPrev = nullptr;

    void gsStatusProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_GSSTATUS") != nullptr;
        static uint64_t sCalls = 0u;
        static uint64_t sLastLog = 0u;
        const uint32_t ra = GPR_U32(ctx, 31);
        if (gGsStatusPrev != nullptr)
        {
            gGsStatusPrev(rdram, ctx, runtime);
        }
        ++sCalls;
        if (sEnv && (sCalls <= 5u || (sCalls - sLastLog) >= 100u))
        {
            sLastLog = sCalls;
            std::fprintf(stderr, "[gsstatus] polls=%llu last=0x%08X ra=0x%08X\n",
                         static_cast<unsigned long long>(sCalls), GPR_U32(ctx, 2), ra);
        }
    }
    PS2Runtime::RecompiledFunction gUnitExitPrev = nullptr;

    void unitWaitExitProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        static uint64_t sExits = 0u;
        ++sExits;
        if (sEnv && (sExits <= 60u || (sExits % 100u) == 0u))
        {
            const uint32_t loader = GPR_U32(ctx, 17);
            const uint32_t mode = runtime->Load32(rdram, ctx, loader + 0x14u);
            const uint32_t st = runtime->Load32(rdram, ctx, loader);
            std::fprintf(stderr, "[unitwait] TAIL-ENTRY #%llu s0=%u mode=%u obj[0]=0x%08X f20=%.3f\n",
                         static_cast<unsigned long long>(sExits), GPR_U32(ctx, 16), mode, st,
                         static_cast<double>(ctx->f[20]));
        }
        if (gUnitExitPrev != nullptr)
        {
            gUnitExitPrev(rdram, ctx, runtime);
        }
    }

    // The three calls inside the fade's wait loop (0x20439C..0x2043F8): 0x1520C0 (object getter),
    // 0x1520F0 (its status byte) and 0x153010 (the timer/flag table). Counting entry vs exit says which one
    // the thread is stuck in when the resumptions stop at 64.
    struct TailCallCount
    {
        const char *name;
        PS2Runtime::RecompiledFunction prev;
        unsigned long long in;
        unsigned long long out;
    };

    static TailCallCount gTailGet = {"1520C0", nullptr, 0u, 0u};
    static TailCallCount gTailStatus = {"1520F0", nullptr, 0u, 0u};
    static TailCallCount gTailFlag = {"153010", nullptr, 0u, 0u};

    void tailCallProbe(TailCallCount *t, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        static const bool sHoldChk = std::getenv("TOL_TRACE_HOLDHIT") != nullptr;
        static const bool sSkipHold = std::getenv("TOL_SKIP_MOVIE_HOLD") != nullptr;
        const uint32_t savedA0 = GPR_U32(ctx, 4);
        const uint32_t savedRa = GPR_U32(ctx, 31);
        ++t->in;
        if (t->prev != nullptr)
        {
            t->prev(rdram, ctx, runtime);
        }
        ++t->out;
        // Debug skip: the 0x2055B0 big wait's own check (0x2057D0, ra=0x2057D8) gets status 1, the loop's
        // normal-exit condition. Nothing else is changed.
        if (sSkipHold && t == &gTailStatus && savedRa == 0x002057D8u && GPR_U32(ctx, 2) == 0u)
        {
            SET_GPR_U32(ctx, 2, 1u);
            static uint32_t sN = 0u;
            if (++sN <= 3u)
            {
                std::fprintf(stderr, "[movie] SKIP-CHECK: 0x1520F0 -> 1 (tcb=0x%08X)\n", savedA0);
            }
        }
        if (sHoldChk && t == &gTailStatus && GPR_U32(ctx, 31) == 0x002057D8u)
        {
            static uint32_t sHoldLogs = 0u;
            if (sHoldLogs < 30u)
            {
                ++sHoldLogs;
                const bool ok = savedA0 >= 0x00100000u && savedA0 + 0x210u < PS2_RAM_SIZE;
                std::fprintf(stderr, "[holdchk] #%u tcb=0x%08X status1F2=%u ret=0x%08X\n", sHoldLogs, savedA0,
                             ok ? static_cast<unsigned>(runtime->Load8(rdram, ctx, savedA0 + 0x1F2u)) : 0xFFu,
                             GPR_U32(ctx, 2));
            }
        }
        if (sEnv && (t->out <= 24u || (t->out % 32u) == 0u))
        {
            std::fprintf(stderr, "[tailcall] %s in=%llu out=%llu ret=0x%08X\n", t->name, t->in, t->out, GPR_U32(ctx, 2));
        }
    }

    // Session 204: the unit tail (FUN_00204240) has TWO waits and only one of them can be observed through a
    // dispatch hook. The 90-iteration wait loop calls 0x1520C0 from ra=0x2043A4; the fade-out loop that follows
    // (`f20 > 0` arm at 0x204524) calls the SAME function from ra=0x20452C. Splitting the count by caller and
    // printing f20/mode makes it visible which of the two the thread is in, and whether f20 ever reaches <= 0
    // (the condition that lets the mode==1 scene-start arm at 0x204444 run). Env: TOL_TRACE_YIELD.
    void tailGetProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        if (sEnv)
        {
            static uint64_t sIter = 0u, sWait = 0u, sFade = 0u;
            static uint32_t sPrevRa = 0xFFFFFFFFu;
            ++sIter;
            const uint32_t ra = GPR_U32(ctx, 31);
            const uint32_t loader = GPR_U32(ctx, 17);
            const bool inWait = (ra == 0x002043A4u);
            const bool inFade = (ra == 0x0020452Cu);
            if (inWait)
                ++sWait;
            if (inFade)
                ++sFade;
            const uint32_t mode = (loader + 0x20u <= PS2_RAM_SIZE && (loader & 3u) == 0u)
                                      ? runtime->Load32(rdram, ctx, loader + 0x14u)
                                      : 0xDEADBEEFu;
            if (sIter <= 6u || inFade || ra != sPrevRa || (sIter % 32u) == 0u)
            {
                std::fprintf(stderr,
                             "[wloop] #%llu ra=0x%08X wait=%llu fade=%llu s1=0x%08X mode=%u s0=%u f20=%.7f\n",
                             static_cast<unsigned long long>(sIter), ra,
                             static_cast<unsigned long long>(sWait), static_cast<unsigned long long>(sFade),
                             loader, mode, GPR_U32(ctx, 16), static_cast<double>(ctx->f[20]));
            }
            sPrevRa = ra;
        }
        tailCallProbe(&gTailGet, rdram, ctx, runtime);
    }
    void tailStatusCallProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        tailCallProbe(&gTailStatus, rdram, ctx, runtime);
    }
    void tailFlagProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        tailCallProbe(&gTailFlag, rdram, ctx, runtime);
    }

    // The mode==1 scene-start tail (0x204438..0x2044A0) and its return. Probes on the call sites name the
    // step that never comes back: 0x204524 is the status re-check path, 0x2044A0 the function's return.
    PS2Runtime::RecompiledFunction gTailReturnPrev = nullptr;
    PS2Runtime::RecompiledFunction gTailStatusPrev = nullptr;

    void tailReturnProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        static uint64_t sN = 0u;
        ++sN;
        if (sEnv && sN <= 40u)
        {
            std::fprintf(stderr, "[tail] RETURN #%llu ra=0x%08X loader=0x%08X\n",
                         static_cast<unsigned long long>(sN), GPR_U32(ctx, 31), GPR_U32(ctx, 17));
        }
        if (gTailReturnPrev != nullptr)
        {
            gTailReturnPrev(rdram, ctx, runtime);
        }
    }

    void tailStatusProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        static uint64_t sN = 0u;
        ++sN;
        if (sEnv && (sN <= 40u || (sN % 200u) == 0u))
        {
            std::fprintf(stderr, "[tail] STATUS-PATH #%llu\n", static_cast<unsigned long long>(sN));
        }
        if (gTailStatusPrev != nullptr)
        {
            gTailStatusPrev(rdram, ctx, runtime);
        }
    }

    // The green dispatcher is FUN_00151e90, entered through FUN_00151ff0(priority); it walks the ready list
    // (head at gp-0x5C, links at TCB+0x1FC) and runs only TCBs whose +0x1F1 equals that priority. Logging
    // the priority plus the list state per call says whether the level is still serviced when a thread
    // stops getting turns (starved inside a serviced level) or the level itself is no longer requested.
    PS2Runtime::RecompiledFunction gWaitGreenDispatchPrev = nullptr;

    void dispatchProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        static uint64_t sCalls = 0u;
        ++sCalls;
        const uint32_t prio = GPR_U32(ctx, 4);
        if (sEnv && (sCalls <= 40u || (sCalls % 200u) == 0u))
        {
            std::fprintf(stderr, "[dispatch] #%llu prio=%u head=0x%08X", static_cast<unsigned long long>(sCalls),
                         prio, runtime->Load32(rdram, ctx, 0x003DB194u));
            static const uint32_t kTcbs[6] = {0x00407160u, 0x00407370u, 0x00407580u,
                                              0x00407790u, 0x004079A0u, 0x00407BB0u};
            for (uint32_t t = 0u; t < 6u; ++t)
            {
                std::fprintf(stderr, " | %08X st%u p%u n%08X", kTcbs[t],
                             runtime->Load8(rdram, ctx, kTcbs[t] + 0x1F0u),
                             runtime->Load8(rdram, ctx, kTcbs[t] + 0x1F1u),
                             runtime->Load32(rdram, ctx, kTcbs[t] + 0x1FCu));
            }
            // Walk the queue the way FUN_00151e90 does (head, then +0x1FC), to see exactly which TCBs the
            // dispatcher will visit on this pass.
            std::fprintf(stderr, " walk=");
            uint32_t node = runtime->Load32(rdram, ctx, 0x003DB194u);
            for (int g = 0; g < 10 && node >= 0x00407160u && node + 0x210u <= 0x00407E00u; ++g)
            {
                std::fprintf(stderr, "%08X->", node);
                node = runtime->Load32(rdram, ctx, node + 0x1FCu);
            }
            std::fprintf(stderr, "%08X\n", node);
        }
        if (gWaitGreenDispatchPrev != nullptr)
        {
            gWaitGreenDispatchPrev(rdram, ctx, runtime);
        }
    }

    // FUN_00151e90 runs a thread's body only on its first pass (+0x1F3 latch); afterwards it goes through
    // FUN_0015243c (save), FUN_00152200 and FUN_0015253c (restore/jump). Those three decide which thread
    // actually executes, so log the TCB the dispatcher stored in the running slot
    // (0x48F750 + level*0x1D0) plus that TCB's saved resume pc and $ra at each pass.
    PS2Runtime::RecompiledFunction gSvcAPrev = nullptr;
    PS2Runtime::RecompiledFunction gSvcBPrev = nullptr;
    PS2Runtime::RecompiledFunction gSaveCtxPrev = nullptr;

    void switchServiceProbe(const char *tag, PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx,
                            PS2Runtime::RecompiledFunction prev)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        static uint64_t sCalls[3] = {0u, 0u, 0u};
        const int which = tag[3] == 'A' ? 0 : tag[3] == 'B' ? 1 : 2;
        ++sCalls[which];
        const uint32_t idx = runtime->Load32(rdram, ctx, 0x003DB1A0u);
        const uint32_t stride = runtime->Load32(rdram, ctx, 0x003DB1B0u);
        const uint32_t slot = 0x0048F750u + idx * stride;
        const uint32_t run = (slot + 4u < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, slot) : 0u;
        uint32_t resume = 0u, savedRa = 0u, alive = 0u;
        if (run >= 0x00407160u && run + 0x210u <= 0x00407E00u)
        {
            resume = runtime->Load32(rdram, ctx, run + 0x1A8u);
            savedRa = runtime->Load32(rdram, ctx, run + 0x1B4u);
            alive = runtime->Load32(rdram, ctx, run + 0x1ACu);
        }
        if (sEnv && (sCalls[which] <= 24u || (sCalls[which] % 200u) == 0u))
        {
            std::fprintf(stderr, "[switch] %s #%llu idx=%u run=0x%08X resume18=0x%08X ra1B4=0x%08X alive=%u\n", tag,
                         static_cast<unsigned long long>(sCalls[which]), idx, run, resume, savedRa, alive);
        }
        // Two events are decisive and must not be sampled away: this thread being selected at all, and any
        // thread reaching the post-switch check with its alive word cleared (the dispatcher deletes those).
        if (sEnv)
        {
            static uint64_t sNotable = 0u;
            const bool isFade = (run == 0x004079A0u);
            const bool isDead = (alive == 0u && run >= 0x00407160u && run + 0x210u <= 0x00407E00u);
            if ((isFade || isDead) && sNotable < 300u)
            {
                ++sNotable;
                std::fprintf(stderr, "[switch] %s NOTABLE %s run=0x%08X alive=%u resume=0x%08X saved=0x%08X\n", tag,
                             isFade ? "fade-selected" : "alive=0", run, alive, resume, savedRa);
            }
        }
        // For TCB 0x4079A0 only: the three services in order, with the value FUN_00152200 will jump to
        // (TCB+0x1B4) and the dispatcher saved node (s0 at 0x48F590+level*stride+0x60), so a restore from a
        // context saved at a different walk position shows up as a changed node/target.
        if (sEnv && run == 0x004079A0u)
        {
            static uint64_t sFadeN = 0u;
            if (++sFadeN <= 300u)
            {
                const uint32_t base = 0x0048F590u + idx * stride;
                const uint32_t savedS0 = (base + 0x64u < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, base + 0x60u) : 0u;
                std::fprintf(stderr,
                             "[fadesw] %s #%llu lvl=%u run=0x4079A0 b4=0x%08X resume18=0x%08X alive=%u savedNode=0x%08X\n",
                             tag, static_cast<unsigned long long>(sFadeN), idx, savedRa, resume, alive, savedS0);
            }
        }
        if (prev != nullptr)
        {
            prev(rdram, ctx, runtime);
        }
    }

    void svcAProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        switchServiceProbe("svcA", runtime, rdram, ctx, gSvcAPrev);
    }
    void svcBProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        switchServiceProbe("svcB", runtime, rdram, ctx, gSvcBPrev);
    }
    void saveCtxProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        switchServiceProbe("save", runtime, rdram, ctx, gSaveCtxPrev);
    }

    // The dispatcher's post-switch decision (Ghidra, FUN_00151e90 @0x151f88..0x151fa4):
    //   jal 0x15253c        ; restore dispatcher context
    //   lw  v0, 0x1AC(s0)   ; alive?
    //   bne v0, zero, next  ; alive -> continue the walk
    //   jal 0x151cf0        ; NOT alive -> DELETE this thread
    // So entering 0x151F90 with s0 = the TCB and +0x1AC == 0 means the thread is being deleted. Log every
    // pass with the TCB and the flag; that names the exact thread and moment of a deletion.
    PS2Runtime::RecompiledFunction gAliveCheckPrev = nullptr;

    void aliveCheckProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        static uint64_t sCalls = 0u;
        ++sCalls;
        const uint32_t tcb = GPR_U32(ctx, 16);
        const uint32_t alive = (tcb + 0x210u <= PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, tcb + 0x1ACu) : 0xFFFFFFFFu;
        if (sEnv && (sCalls <= 40u || alive == 0u || (sCalls % 200u) == 0u))
        {
            std::fprintf(stderr, "[alive] #%llu tcb=0x%08X alive=%u%s\n", static_cast<unsigned long long>(sCalls), tcb,
                         alive, alive == 0u ? "  <== DELETE" : "");
        }
        if (gAliveCheckPrev != nullptr)
        {
            gAliveCheckPrev(rdram, ctx, runtime);
        }
    }

    // The unit mode lives at loader+0x14 (0x63D890). The mode==1 tail calls the scene start (FUN_00285E80)
    // only while it is still 1; the other arm (0x204460) skips straight to teardown and returns. Log every
    // change so the moment the unit advances (or the app job advances it early) is visible.
    void modeChangeSample(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        if (!sEnv)
            return;
        static uint32_t sMode = 0xFFFFFFFFu;
        static uint64_t sChanges = 0u;
        const uint32_t mode = runtime->Load32(rdram, ctx, 0x0063D894u);
        if (mode != sMode)
        {
            sMode = mode;
            ++sChanges;
            std::fprintf(stderr, "[mode] -> %u (change #%llu) at ra=0x%08X\n", mode,
                         static_cast<unsigned long long>(sChanges), GPR_U32(ctx, 31));
        }
    }

    // FUN_00164B90 + func_153300 are the mode!=1 teardown arm of the tail; the scene start is FUN_00285E80.
    // Seeing these fire without 285E80 proves which arm ran.
    PS2Runtime::RecompiledFunction gTeardownPrev = nullptr;

    void teardownProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        static uint64_t sN = 0u;
        ++sN;
        if (sEnv && sN <= 20u)
        {
            std::fprintf(stderr, "[tailpath] 0x164B90 (mode!=1 teardown) #%llu a0=0x%08X mode=%u\n",
                         static_cast<unsigned long long>(sN), GPR_U32(ctx, 4),
                         runtime->Load32(rdram, ctx, 0x0063D894u));
        }
        if (gTeardownPrev != nullptr)
        {
            gTeardownPrev(rdram, ctx, runtime);
        }
    }

    // The backward edge at 0x2043F8 is emitted as `if (runtime->eeCheckpointDue()) return;`, so a preemption
    // there parks the guest with pc = 0x20439C (the `jal func_1520C0`). That pc is ONLY ever entered again by
    // a dispatch, so hooking it tells exactly whether the resume happens (and with which registers).
    PS2Runtime::RecompiledFunction gFadeResumePrev = nullptr;

    void fadeResumeProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        static uint64_t sN = 0u;
        ++sN;
        if (sEnv && (sN <= 12u || (sN % 100u) == 0u))
        {
            std::fprintf(stderr, "[faderesume] #%llu ra=0x%08X s0=%u s1=0x%08X sp=0x%08X\n",
                         static_cast<unsigned long long>(sN), GPR_U32(ctx, 31), GPR_U32(ctx, 16), GPR_U32(ctx, 17),
                         GPR_U32(ctx, 29));
        }
        if (gFadeResumePrev != nullptr)
        {
            gFadeResumePrev(rdram, ctx, runtime);
        }
    }
    // The green dispatcher walks the ready list through FUN_001517c0: `next(tcb) = *(tcb+0x1FC)`, or the head at
    // gp-0x5C when the argument is 0. Logging only the steps that touch the fade TCB (0x4079A0) says whether the
    // walk still hands it to the run branch after its 64th return, and what the walk does when it leaves it.
    PS2Runtime::RecompiledFunction gWalkPrev = nullptr;

    void walkProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        const uint32_t from = GPR_U32(ctx, 4);
        if (gWalkPrev != nullptr)
        {
            gWalkPrev(rdram, ctx, runtime);
        }
        const uint32_t next = GPR_U32(ctx, 2);
        // Field-level watch: the walk stopped reaching 0x4079A0 right at the 64th dispatch (session 203.18), so
        // track the link into it (0x407580.next), the node's state/alive and the ready head, and print every
        // CHANGE with a timestamp. Whichever changes first at the stop names the guest helper that did it.
        if (sEnv)
        {
            static uint32_t sLink = 0xFFFFFFFFu, sState = 0xFFFFFFFFu, sAlive = 0xFFFFFFFFu, sHead = 0xFFFFFFFFu;
            static bool sInit = false;
            const uint32_t link = runtime->Load32(rdram, ctx, 0x0040767Cu); // 0x407580 + 0x1FC
            const uint32_t st = runtime->Load8(rdram, ctx, 0x00407B90u);    // 0x4079A0 + 0x1F0
            const uint32_t al = runtime->Load32(rdram, ctx, 0x00407B4Cu);   // 0x4079A0 + 0x1AC
            const uint32_t hd = runtime->Load32(rdram, ctx, 0x003DB194u);
            if (!sInit || link != sLink || st != sState || al != sAlive || hd != sHead)
            {
                const uint64_t t = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
                std::fprintf(stderr,
                             "[link] t=%llu 407580.next 0x%08X->0x%08X state %u->%u alive %u->%u head 0x%08X->0x%08X\n",
                             static_cast<unsigned long long>(t), sLink, link, sState, st, sAlive, al, sHead, hd);
                sLink = link;
                sState = st;
                sAlive = al;
                sHead = hd;
                sInit = true;
            }
        }
        if (sEnv && (next == 0x004079A0u || from == 0x004079A0u))
        {
            static uint64_t sReach = 0u, sLeave = 0u;
            if (next == 0x004079A0u)
            {
                if (++sReach <= 400u)
                {
                    const uint64_t tolT = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
                    std::fprintf(stderr, "[walk] REACH t=%llu #%llu from=0x%08X -> 0x4079A0\n",
                                 static_cast<unsigned long long>(tolT),
                                 static_cast<unsigned long long>(sReach), from);
                }
            }
            else
            {
                if (++sLeave <= 120u)
                    std::fprintf(stderr, "[walk] LEAVE #%llu from=0x4079A0 -> next=0x%08X\n",
                                 static_cast<unsigned long long>(sLeave), next);
            }
        }
    }

    // The run branch runs a TCB only when its priority (+0x1F1) equals the dispatcher argument, so a level that
    // stops being requested starves every thread at it even though the walk keeps reaching them. Log the
    // argument and the head per dispatcher entry, samples only.
    PS2Runtime::RecompiledFunction gDispEntryPrev = nullptr;

    void dispEntryProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        static uint64_t sN = 0u;
        ++sN;
        if (sEnv && (sN <= 40u || (sN % 400u) == 0u))
            std::fprintf(stderr, "[dispe] #%llu arg(prio)=%u head=0x%08X\n",
                         static_cast<unsigned long long>(sN), GPR_U32(ctx, 4),
                         runtime->Load32(rdram, ctx, 0x003DB194u));
        if (gDispEntryPrev != nullptr)
            gDispEntryPrev(rdram, ctx, runtime);
    }

    // FUN_001520a0(prio) is `return (int16_t)*(0x48F570 + prio*2)` - the per-priority ready COUNT - and
    // FUN_00151ff0 only calls the dispatcher when it is non-zero. So "level-4 dispatch stops" means ready[4]
    // reached 0. Log prio, the returned count and all eight counters whenever the prio-4 count changes.
    PS2Runtime::RecompiledFunction gGatePrev = nullptr;

    void gateProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        const uint32_t prio = GPR_U32(ctx, 4);
        if (gGatePrev != nullptr)
            gGatePrev(rdram, ctx, runtime);
        if (!sEnv)
            return;
        static uint64_t sN = 0u;
        ++sN;
        const int32_t ret = static_cast<int32_t>(GPR_U32(ctx, 2));
        static int32_t sLast4 = 0x7FFFFFFF;
        if (prio == 4u && ret != sLast4)
        {
            sLast4 = ret;
            std::fprintf(stderr, "[gate] prio=4 -> %d (call #%llu) ready[0..7]=", ret,
                         static_cast<unsigned long long>(sN));
            for (uint32_t q = 0u; q < 8u; ++q)
            {
                std::fprintf(stderr, "%s%d", q ? "," : "",
                             static_cast<int>(static_cast<int16_t>(runtime->Load16(rdram, ctx, 0x0048F570u + q * 2u))));
            }
            std::fprintf(stderr, "\\n");
        }
        if (sN <= 24u)
            std::fprintf(stderr, "[gate] #%llu prio=%u ret=%d\\n", static_cast<unsigned long long>(sN), prio, ret);
    }

    // Queue helpers the PCSX2 write watchpoint named for TCB 0x4079A0 (0x151D64 writes state 3, 0x151D24 the
    // requeue); the reference re-runs that burst every ~5 s. A cadence difference here is the starvation cause.
    PS2Runtime::RecompiledFunction gReq24Prev = nullptr;
    PS2Runtime::RecompiledFunction gReq64Prev = nullptr;

    void requeueProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, PS2Runtime::RecompiledFunction prev,
                      const char *tag)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        if (sEnv)
        {
            static uint64_t sN[2] = {0u, 0u};
            const int which = (tag[3] == '6') ? 1 : 0;
            if (++sN[which] <= 120u)
            {
                const uint64_t t = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
                std::fprintf(stderr, "[requeue] %s t=%llu #%llu ra=0x%08X s0=0x%08X a0=0x%08X a1=0x%08X\n", tag,
                             static_cast<unsigned long long>(t), static_cast<unsigned long long>(sN[which]),
                             GPR_U32(ctx, 31), GPR_U32(ctx, 16), GPR_U32(ctx, 4), GPR_U32(ctx, 5));
            }
        }
        if (prev != nullptr) prev(rdram, ctx, runtime);
    }

    void requeue24Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        requeueProbe(rdram, ctx, runtime, gReq24Prev, "D24");
    }

    void requeue64Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        requeueProbe(rdram, ctx, runtime, gReq64Prev, "D64");
    }

    // The reference re-establishes the level-4 loader/fade thread every ~5 s through the 0x151AC0-0x151FB0
    // helper cluster (session 203.29). These two entries bracket that burst; counting them in the port says
    // whether the establish sequence runs once or never.
    PS2Runtime::RecompiledFunction gEstC80Prev = nullptr;
    PS2Runtime::RecompiledFunction gEstEF0Prev = nullptr;
    // Interior entries each need their own prev slot: the dense table is addressed per 4-byte PC, so
    // 0x1652E8 / 0x151C80 and 0x165210 / 0x151EF0 are distinct slots and must not share a prev pointer.
    PS2Runtime::RecompiledFunction gEst1652E8Prev = nullptr;
    PS2Runtime::RecompiledFunction gEst165210Prev = nullptr;
    PS2Runtime::RecompiledFunction gReq24BPrev = nullptr;

    void estabProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, PS2Runtime::RecompiledFunction prev,
                    const char *tag)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_YIELD") != nullptr;
        if (sEnv)
        {
            static uint64_t sN[2] = {0u, 0u};
            const int which = (tag[3] == 'E') ? 1 : 0;
            if (++sN[which] <= 120u)
            {
                const uint64_t t = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
                std::fprintf(stderr, "[estab] %s t=%llu #%llu ra=0x%08X s0=0x%08X a0=0x%08X\n", tag,
                             static_cast<unsigned long long>(t), static_cast<unsigned long long>(sN[which]),
                             GPR_U32(ctx, 31), GPR_U32(ctx, 16), GPR_U32(ctx, 4));
            }
        }
        if (prev != nullptr) prev(rdram, ctx, runtime);
    }

    void estabC80Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        estabProbe(rdram, ctx, runtime, gEstC80Prev, "C80");
    }

    void estabEF0Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        estabProbe(rdram, ctx, runtime, gEstEF0Prev, "EF0");
    }

    void estab1652E8Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        estabProbe(rdram, ctx, runtime, gEst1652E8Prev, "C80");
    }

    void estab165210Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        estabProbe(rdram, ctx, runtime, gEst165210Prev, "EF0");
    }

    void requeue24BProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        requeueProbe(rdram, ctx, runtime, gReq24BPrev, "D24");
    }

    void installYieldProbes(PS2Runtime &runtime)
    {
        // TOL_TRACE_ORDER's orderYieldProbe owns 0x15231C when it is on; do not steal the slot from it.
        if (std::getenv("TOL_TRACE_YIELD") != nullptr && std::getenv("TOL_TRACE_ORDER") == nullptr)
        {
            if (runtime.lookupFunction(0x0015231Cu) != nullptr)
            {
                gYieldTracePrev = runtime.lookupFunction(0x0015231Cu);
                runtime.replaceFunction(0x0015231Cu, &yieldTraceProbe);
            }
        }
        // The unit-wait probes sit on the yield loop (0x2043F0) and its exit, which run every game frame
        // while a card waits; keep them opt-in so the shipping path pays nothing.
        if (std::getenv("TOL_TRACE_YIELD") != nullptr && runtime.lookupFunction(0x002043F0u) != nullptr)
        {
            gUnitWaitPrev = runtime.lookupFunction(0x002043F0u);
            runtime.replaceFunction(0x002043F0u, &unitWaitResumeProbe);
        }
        if (std::getenv("TOL_TRACE_GSSTATUS") != nullptr)
        {
            PS2Runtime::RecompiledFunction st = runtime.lookupFunction(0x00102DB0u);
            std::fprintf(stderr, "[gsstatus] INSTALL 0x102DB0=%s\n", st != nullptr ? "ok" : "NULL");
            if (st != nullptr)
            {
                gGsStatusPrev = st;
                runtime.replaceFunction(0x00102DB0u, &gsStatusProbe);
            }
            PS2Runtime::RecompiledFunction fl = runtime.lookupFunction(0x00139AD0u);
            std::fprintf(stderr, "[gsstatus] INSTALL 0x139AD0=%s\n", fl != nullptr ? "ok" : "NULL");
            if (fl != nullptr)
            {
                gGsFlushPrev = fl;
                runtime.replaceFunction(0x00139AD0u, &gsFlushProbe);
            }
            auto installTimed = [&runtime](uint32_t addr, TolProcTimer *t, PS2Runtime::RecompiledFunction probe) {
                PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(addr);
                if (fn == nullptr)
                {
                    std::fprintf(stderr, "[proctime] INSTALL 0x%08X=NULL\n", addr);
                    return;
                }
                t->prev = fn;
                runtime.replaceFunction(addr, probe);
            };
            installTimed(0x001F7F30u, &gTimerPad, &timedPadProbe);
            installTimed(0x00152940u, &gTimerSvc, &timedSvcProbe);
            installTimed(0x001F7A30u, &gTimerDraw, &timedDrawProbe);
            installTimed(0x00281490u, &gTimerAsk, &timedAskProbe);
        }
        if (std::getenv("TOL_TRACE_YIELD") != nullptr && runtime.lookupFunction(0x00204400u) != nullptr)
        {
            gUnitExitPrev = runtime.lookupFunction(0x00204400u);
            runtime.replaceFunction(0x00204400u, &unitWaitExitProbe);
        }
        if (std::getenv("TOL_TRACE_YIELD") != nullptr && runtime.lookupFunction(0x002044A0u) != nullptr)
        {
            gTailReturnPrev = runtime.lookupFunction(0x002044A0u);
            runtime.replaceFunction(0x002044A0u, &tailReturnProbe);
        }
        if (std::getenv("TOL_TRACE_YIELD") != nullptr && runtime.lookupFunction(0x00204524u) != nullptr)
        {
            gTailStatusPrev = runtime.lookupFunction(0x00204524u);
            runtime.replaceFunction(0x00204524u, &tailStatusProbe);
        }
        if (std::getenv("TOL_TRACE_YIELD") != nullptr)
        {
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x00151FF0u))
            {
                gWaitGreenDispatchPrev = f;
                runtime.replaceFunction(0x00151FF0u, &dispatchProbe);
            }
        }
        // These wrappers are trace-only. Installing them unconditionally perturbed the hot microkernel path
        // and, because two interior addresses shared one prev pointer, 0x165210 (the loader job's vtable+8
        // entry thunk) ended up calling the wrong row instead of FUN_002062A0.
        if (std::getenv("TOL_TRACE_YIELD") != nullptr)
        {
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x001652E8u))
            {
                gEst1652E8Prev = f;
                runtime.replaceFunction(0x001652E8u, &estab1652E8Probe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x00165210u))
            {
                gEst165210Prev = f;
                runtime.replaceFunction(0x00165210u, &estab165210Probe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x00151C80u))
            {
                gEstC80Prev = f;
                runtime.replaceFunction(0x00151C80u, &estabC80Probe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x00151EF0u))
            {
                gEstEF0Prev = f;
                runtime.replaceFunction(0x00151EF0u, &estabEF0Probe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x00151CF0u))
            {
                gReq24Prev = f;
                runtime.replaceFunction(0x00151CF0u, &requeue24Probe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x00151D24u))
            {
                gReq24BPrev = f;
                runtime.replaceFunction(0x00151D24u, &requeue24BProbe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x00151D64u))
            {
                gReq64Prev = f;
                runtime.replaceFunction(0x00151D64u, &requeue64Probe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x001520A0u))
            {
                gGatePrev = f;
                runtime.replaceFunction(0x001520A0u, &gateProbe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x00151E90u))
            {
                gDispEntryPrev = f;
                runtime.replaceFunction(0x00151E90u, &dispEntryProbe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x001517C0u))
            {
                gWalkPrev = f;
                runtime.replaceFunction(0x001517C0u, &walkProbe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x0020439Cu))
            {
                gFadeResumePrev = f;
                runtime.replaceFunction(0x0020439Cu, &fadeResumeProbe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x00164B90u))
            {
                gTeardownPrev = f;
                runtime.replaceFunction(0x00164B90u, &teardownProbe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x0015243Cu))
            {
                gSaveCtxPrev = f;
                runtime.replaceFunction(0x0015243Cu, &saveCtxProbe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x00152200u))
            {
                gSvcAPrev = f;
                runtime.replaceFunction(0x00152200u, &svcAProbe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x0015253Cu))
            {
                gSvcBPrev = f;
                runtime.replaceFunction(0x0015253Cu, &svcBProbe);
            }
        }
        if (std::getenv("TOL_TRACE_YIELD") != nullptr || std::getenv("TOL_SKIP_MOVIE_HOLD") != nullptr)
        {
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x001520C0u))
            {
                gTailGet.prev = f;
                runtime.replaceFunction(0x001520C0u, &tailGetProbe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x001520F0u))
            {
                gTailStatus.prev = f;
                runtime.replaceFunction(0x001520F0u, &tailStatusCallProbe);
            }
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x00153010u))
            {
                gTailFlag.prev = f;
                runtime.replaceFunction(0x00153010u, &tailFlagProbe);
            }
        }
    }

    void installFadeProbes(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x00204240u) != nullptr)
        {
            gFadePrev = runtime.lookupFunction(0x00204240u);
            runtime.replaceFunction(0x00204240u, &fadeProbe);
        }
        // The fade's pre-wait calls the trampoline at 0x1F7310 (`j 0x1F8480`), not the target directly - probing
        // the target never fires. 0x1F8480 returns 0xFF when the object handed to it is null, and the loop waits
        // for 0, so a null object is an infinite wait.
        if (runtime.lookupFunction(0x001F7310u) != nullptr)
        {
            gFadeWaitPrev = runtime.lookupFunction(0x001F7310u);
            runtime.replaceFunction(0x001F7310u, &fadeWaitProbe);
        }
        if (runtime.lookupFunction(0x00204380u) != nullptr)
        {
            gFadeLoopPrev = runtime.lookupFunction(0x00204380u);
            runtime.replaceFunction(0x00204380u, &fadeLoopProbe);
        }
        // Post-fade scene start (see sceneStartLog): the three calls in FUN_00204240's mode==1 tail.
        installSceneStartProbes(runtime);
    }

    // Only two writers touch an object's busy byte:
    //   0x20D370 (vtable+0x18):  obj+4 = a1; obj+8 = a2; if (obj+4) successor->vtable[0x34]()
    //   0x20D3C0 (vtable+0x20):  obj+8 = a1
    // State 4 clears it through the second one. Logging both for the app object (0x63E3D0) names the code that
    // sets it again - the $ra is the caller.
    void busyWriterProbeImpl(const char *tag, uint32_t valueReg, uint8_t *rdram, R5900Context *ctx,
                             PS2Runtime *runtime, PS2Runtime::RecompiledFunction prev)
    {
        const uint32_t obj = GPR_U32(ctx, 4);
        const uint32_t value = GPR_U32(ctx, valueReg);
        const uint32_t ra = GPR_U32(ctx, 31);
        const uint32_t a1 = GPR_U32(ctx, 5);
        const uint32_t a2 = GPR_U32(ctx, 6);
        if (prev != nullptr)
        {
            prev(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && obj == 0x0063E3D0u && (sCalls <= 24u || (sCalls % 200u) == 0u))
        {
            const uint32_t busy = (obj + 8u < PS2_RAM_SIZE) ? runtime->Load8(rdram, ctx, obj + 8u) : 0u;
            std::fprintf(stderr, "[busy] %s app a1=0x%08X a2=0x%08X set=%u -> busy=%u ra=0x%08X\n", tag, a1, a2,
                         value, busy, ra);
        }
    }

    void busyAttachProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // 0x20D370(obj, a1 -> +4, a2 -> +8)
        busyWriterProbeImpl("attach20D370", 6u, rdram, ctx, runtime, gBusyAttachPrev);
    }

    void busySetProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // 0x20D3C0(obj, a1 -> +8)
        busyWriterProbeImpl("set20D3C0", 5u, rdram, ctx, runtime, gBusySetPrev);
    }

    void installBusyWriterProbes(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x0020D370u) != nullptr)
        {
            gBusyAttachPrev = runtime.lookupFunction(0x0020D370u);
            runtime.replaceFunction(0x0020D370u, &busyAttachProbe);
        }
        if (runtime.lookupFunction(0x0020D3C0u) != nullptr)
        {
            gBusySetPrev = runtime.lookupFunction(0x0020D3C0u);
            runtime.replaceFunction(0x0020D3C0u, &busySetProbe);
        }
    }

    // 0x165400 is the loader thread's per-unit step. The AppCell "app job" (FUN_00366090) is invoked from it as
    // vtable+0x0C of the secondary vtable 0x3DA380 - it is NOT a thread, so there is no CreateThread to re-arm.
    // If this step stops being called (or stops returning success) after the app loop clears its busy flag, that
    // is why no new scene job is submitted.
    void loaderStepProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t arg = GPR_U32(ctx, 4);
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        ++gLoaderStepCalls;
        // 0x165400 dispatches through `(**(code**)(*(int*)(obj+0x10) + 0xc))()`. Dumping the object's secondary
        // vtable and its slots at each call shows why the later units (obj 0x63D890) do not reach the app job.
        if (sEnv && sCalls <= 8u)
        {
            const uint32_t vt = (arg + 0x14u < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, arg + 0x10u) : 0u;
            const bool vtOk = (vt >= 0x00100000u && vt + 0x18u < PS2_RAM_SIZE);
            std::fprintf(stderr,
                         "[loaderobj] #%u obj=0x%08X vt(+10)=0x%08X vt[0]=0x%08X vt[8]=0x%08X vt[C]=0x%08X "
                         "vt[10]=0x%08X vt[14]=0x%08X obj+4=0x%08X obj+8=%u\n",
                         sCalls, arg, vt, vtOk ? runtime->Load32(rdram, ctx, vt + 0x00u) : 0u,
                         vtOk ? runtime->Load32(rdram, ctx, vt + 0x08u) : 0u,
                         vtOk ? runtime->Load32(rdram, ctx, vt + 0x0cu) : 0u,
                         vtOk ? runtime->Load32(rdram, ctx, vt + 0x10u) : 0u,
                         vtOk ? runtime->Load32(rdram, ctx, vt + 0x14u) : 0u,
                         (arg + 0x0cu < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, arg + 0x04u) : 0u,
                         (arg + 0x0cu < PS2_RAM_SIZE) ? static_cast<unsigned>(runtime->Load8(rdram, ctx, arg + 0x08u)) : 0u);
        }
        if (gLoaderStepPrev != nullptr)
        {
            gLoaderStepPrev(rdram, ctx, runtime);
        }
        if (sEnv && (sCalls <= 8u || (sCalls % 100u) == 0u))
            std::fprintf(stderr, "[loaderstep] #%u a0=0x%08X v0=0x%08X\n", sCalls, arg, GPR_U32(ctx, 2));
    }

    void installLoaderStepProbe(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x00165400u) != nullptr)
        {
            gLoaderStepPrev = runtime.lookupFunction(0x00165400u);
            runtime.replaceFunction(0x00165400u, &loaderStepProbe);
        }
    }

    // FUN_00365FD0 is the app's outer state 4: first call sets phase=1 and returns 0, second call invokes
    // app->vtable[0x20](app,0), sets next=0 and returns 1 - after which 0x365630 sets outer=0, a state with no
    // handler at all. Logging both calls (and the phase) says whether the hand-off completes or stalls halfway.
    void state4Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t app = GPR_U32(ctx, 4);
        const bool ok = (app >= 0x00100000u && app + 0x90u < PS2_RAM_SIZE);
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        const bool log = sEnv && (sCalls <= 12u || (sCalls % 100u) == 0u);
        if (log)
        {
            std::fprintf(stderr, "[state4] #%u ENTER app=0x%08X outer(+70)=%u phase(+74)=%d next(+72)=0x%04X\n",
                         sCalls, app, ok ? static_cast<unsigned>(runtime->Load16(rdram, ctx, app + 0x70u)) : 0u,
                         ok ? static_cast<int>(runtime->Load32(rdram, ctx, app + 0x74u)) : -1,
                         ok ? static_cast<unsigned>(runtime->Load16(rdram, ctx, app + 0x72u)) : 0u);
        }
        if (gState4Prev != nullptr)
        {
            gState4Prev(rdram, ctx, runtime);
        }
        if (log)
        {
            std::fprintf(stderr, "[state4] #%u EXIT  v0=%u phase(+74)=%d next(+72)=0x%04X\n", sCalls,
                         GPR_U32(ctx, 2), ok ? static_cast<int>(runtime->Load32(rdram, ctx, app + 0x74u)) : -1,
                         ok ? static_cast<unsigned>(runtime->Load16(rdram, ctx, app + 0x72u)) : 0u);
        }
    }

    void installState4Probe(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x00365FD0u) != nullptr)
        {
            gState4Prev = runtime.lookupFunction(0x00365FD0u);
            runtime.replaceFunction(0x00365FD0u, &state4Probe);
        }
    }

    // TOL_TRACE_APPSTEP=1: the app cell's outer step (0x365630) switches +0x70 to +0x72 when a state handler
    // reports done. The boot loader (0x63D850, vtable 0x3D4770) loops on its own +0x14 while this state machine
    // has not finished, which is why unit 1 is re-created after the opening movie. Log state transitions and any
    // change of the loader's +0x14 so the hand-off is a timestamped fact instead of an inference.
    PS2Runtime::RecompiledFunction gAppStepPrev = nullptr;

    void appStepProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t app = GPR_U32(ctx, 4);
        const bool ok = (app >= 0x00100000u && app + 0x84u < PS2_RAM_SIZE);
        const uint16_t outerBefore = ok ? runtime->Load16(rdram, ctx, app + 0x70u) : 0u;
        const uint16_t nextBefore = ok ? runtime->Load16(rdram, ctx, app + 0x72u) : 0u;
        const uint32_t phaseBefore = ok ? runtime->Load32(rdram, ctx, app + 0x74u) : 0u;
        const uint32_t loaderBefore = runtime->Load32(rdram, ctx, 0x0063D850u + 0x14u);
        if (gAppStepPrev != nullptr)
        {
            gAppStepPrev(rdram, ctx, runtime);
        }
        static uint32_t sCalls = 0u;
        ++sCalls;
        const uint16_t outerAfter = ok ? runtime->Load16(rdram, ctx, app + 0x70u) : 0u;
        const uint32_t loaderAfter = runtime->Load32(rdram, ctx, 0x0063D850u + 0x14u);
        const bool stateChanged = outerBefore != outerAfter;
        const bool loaderChanged = loaderBefore != loaderAfter;
        static const bool sEnv = std::getenv("TOL_TRACE_APPSTEP") != nullptr;
        if (sEnv && (stateChanged || loaderChanged || sCalls <= 4u))
        {
            std::fprintf(stderr,
                         "[appstep] #%u app=0x%08X outer %u->%u next=0x%04X phase=%u loader %u->%u\n", sCalls, app,
                         static_cast<unsigned>(outerBefore), static_cast<unsigned>(outerAfter),
                         static_cast<unsigned>(nextBefore), phaseBefore, loaderBefore, loaderAfter);
        }
    }

    void installAppStepProbe(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x00365630u) != nullptr)
        {
            gAppStepPrev = runtime.lookupFunction(0x00365630u);
            runtime.replaceFunction(0x00365630u, &appStepProbe);
        }
    }

    // TOL_BOOT_DONE: FUN_00204690 is the boot loader's step; its argument is the loader object and +0x14 the
    // "TTL LOOP" state it registers with the async-load manager and loops on. Capture the address from the
    // function itself instead of assuming the object.
    PS2Runtime::RecompiledFunction gLoaderLoopPrev = nullptr;

    void loaderLoopProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t loader = GPR_U32(ctx, 4);
        if (loader >= 0x00100000u && loader + 0x18u < PS2_RAM_SIZE)
        {
            gLoaderStateAddr.store(loader + 0x14u, std::memory_order_relaxed);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_APPSTEP") != nullptr;
        static uint32_t sCalls = 0u;
        const uint32_t before = (loader >= 0x00100000u && loader + 0x18u < PS2_RAM_SIZE)
                                    ? runtime->Load32(rdram, ctx, loader + 0x14u)
                                    : 0u;
        if (gLoaderLoopPrev != nullptr)
        {
            gLoaderLoopPrev(rdram, ctx, runtime);
        }
        ++sCalls;
        const uint32_t after = (loader >= 0x00100000u && loader + 0x18u < PS2_RAM_SIZE)
                                   ? runtime->Load32(rdram, ctx, loader + 0x14u)
                                   : 0u;
        if (sEnv && (sCalls <= 8u || before != after))
        {
            std::fprintf(stderr, "[loaderloop] #%u loader=0x%08X state %u->%u\n", sCalls, loader, before, after);
        }
    }

    void installLoaderLoopProbe(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x00204690u) != nullptr)
        {
            gLoaderLoopPrev = runtime.lookupFunction(0x00204690u);
            runtime.replaceFunction(0x00204690u, &loaderLoopProbe);
        }
    }

    // TOL_TRACE_SVC6=1: the graphics/title thread (entry 0x198F38) calls service dispatcher slot 6 every loop
    // iteration; table 0x49C6A0 slot 6 holds {0x259500, 0} (registered by FUN_00253548). The handler is reached
    // through jalr, so wrapping FUN_00259500 intercepts every call (the dispatcher itself is called directly and
    // cannot be replaced). Log the handler's gates and return value:
    //   *(0x3B9A20) == 1        -> FUN_00259568  (manager +0x10)
    //   *(0x3B9A0C) == 1        -> the DAT_003B9A0C gate inside FUN_00259780
    //   FUN_00259780(a0) result -> the dispatcher's OR, i.e. "the thread has work".
    PS2Runtime::RecompiledFunction gSvc6Prev = nullptr;
    PS2Runtime *gTolRuntimeInstance = nullptr;
    uint8_t *gTolRdramBase = nullptr;

    // TOL_TITLE_CHAIN=1: the movie stage's "show" callback (FUN_002062A0, vtable 0x3D47D0+8) is never entered
    // in the port, so the title chain (FUN_003353C0 -> FUN_002542D0 -> ... -> ResumeThread(6)) never starts
    // and tid 6 (entry 0x198F38, the reference's title/graphics thread) stays suspended. Start the chain once
    // when the title phase becomes active, using the scene manager captured from the stage object (+0x14).
    // Called from both the frame tick and the per-VBlank pump (whichever runs first) so a run that skips the
    // frame tick during the host movie's last window still starts the chain deterministically.
    void maybeQueueTitleChain(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
    {
        static const bool sTitleChain = std::getenv("TOL_TITLE_CHAIN") != nullptr;
        if (!sTitleChain || !tolTitlePhaseActive())
            return;
        bool expected = false;
        if (!gTitleChainQueued.compare_exchange_strong(expected, true, std::memory_order_relaxed))
            return;
        const uint32_t mgr = gMovieSceneManager.load(std::memory_order_relaxed);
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
            gBusySleeperTid.store(runtime->eeScheduler().currentThreadId(), std::memory_order_relaxed);
            // TOL_TITLE_CLEAR24=1 (diagnostic/fix candidate): the stream manager's busy word
            // (0x3B9A34) is 1 and never returns to 0, which makes FUN_00259848 skip the only registered
            // entry. Clearing it lets the next service iteration process the entry.
            if (std::getenv("TOL_TITLE_CLEAR24") != nullptr)
            {
                std::fprintf(stderr, "[titlechain] mgr24 0x%08X -> 0\n",
                             runtime->Load32(rdram, ctx, 0x003B9A34u));
                runtime->Store32(rdram, ctx, 0x003B9A34u, 0u);
            }
            // TOL_TITLE_SEED24=1 (diagnostic): the movie object (0xB64A40) never receives the CRI
            // "stream ready" event that sets its +0x4C to 3 (FUN_00253D70 -> 0x253C00 -> 0x268208), so its
            // state machine stays at 1 and FUN_00268570 never calls 0x268688. Seed the word once and watch
            // how far the decode chain gets; if it stops at 0x266540/0x267CA0 the IOP read is the only gap.
            if (std::getenv("TOL_TITLE_SEED24") != nullptr)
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
        static const bool env = std::getenv("TOL_TITLE_WAKE") != nullptr;
        if (!env || gTolRuntimeInstance == nullptr || gTolRdramBase == nullptr || !tolTitlePhaseActive())
            return;
        if (!gTitleChainQueued.load(std::memory_order_relaxed))
        {
            R5900Context baseCtx{};
            if (GuestThread *cur = gTolRuntimeInstance->eeScheduler().thread(
                    gTolRuntimeInstance->eeScheduler().currentThreadId()))
                baseCtx = cur->context;
            maybeQueueTitleChain(gTolRuntimeInstance, gTolRdramBase, &baseCtx);
        }
        // TOL_PAD_INJECT=1: the loader's "PRESS START" node (FUN_002055B0) tests the guest's cached pad
        // word at 0x496AD0 (`FUN_00153010(0) & 8`, PAD_START), which the pad service normally refreshes
        // asynchronously from the IOP. While the EE is parked inside that node nothing polls the pad, so
        // the word stays 0 and the node always takes its timeout path. Mirroring the held mask into it
        // per VBlank is what the hardware pad module does for the reference.
        if (std::getenv("TOL_PAD_INJECT") != nullptr)
        {
            const uint32_t held = ps2PadHeldMask();
            std::memcpy(gTolRdramBase + 0x00496AD0u, &held, sizeof(held));
            static uint32_t sLastHeld = 0u;
            if (held != sLastHeld)
            {
                sLastHeld = held;
                std::fprintf(stderr, "[padinject] held -> 0x%04X\n", held);
            }
        }
        uint32_t mgr24 = 0u;
        std::memcpy(&mgr24, gTolRdramBase + 0x003B9A34u, sizeof(mgr24));
        auto &ee = gTolRuntimeInstance->eeScheduler();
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
            if (std::getenv("TOL_TITLE_SEED4") != nullptr)
            {
                const uint32_t four = 4u;
                std::memcpy(gTolRdramBase + 0x00B64A40u + 0x48u, &four, sizeof(four));
                std::memcpy(gTolRdramBase + 0x00B64A40u + 0x4Cu, &four, sizeof(four));
                static bool sLogged = false;
                if (!sLogged)
                {
                    sLogged = true;
                    auto peek = [](uint32_t a) {
                        uint32_t v = 0u;
                        std::memcpy(&v, gTolRdramBase + a, sizeof(v));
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
        if (const char *vramDir = std::getenv("TOL_DUMP_TITLE_VRAM_DIR"))
        {
            if (sTicks == 30u || sTicks == 90u || sTicks == 150u)
            {
                if (const uint8_t *v = gTolRuntimeInstance->memory().getGSVRAM())
                {
                    char path[512];
                    std::snprintf(path, sizeof(path), "%s/title_vram_%04u.bin", vramDir, sTicks);
                    if (std::FILE *fp = std::fopen(path, "wb"))
                    {
                        std::fwrite(v, 1u, 4u << 20, fp);
                        std::fclose(fp);
                        std::fprintf(stderr, "[titlevramdump] tick=%u -> %s\n", sTicks, path);
                    }
                }
            }
        }
        if (std::getenv("TOL_TRACE_TITLEENT") != nullptr && ((sTicks % 120u) == 0u))
        {
            auto peek32 = [](uint32_t a) {
                uint32_t v = 0u;
                std::memcpy(&v, gTolRdramBase + a, sizeof(v));
                return v;
            };
            const uint32_t node = peek32(0x003DB31Cu);
            const uint8_t flag = node + 0x28u < PS2_RAM_SIZE ? gTolRdramBase[node + 0x28u] : 0u;
            std::fprintf(stderr,
                         "[titlenode] #%u node=0x%08X flag+28=%u vt=0x%08X | globals 28c=%08X 35c=%08X "
                         "2c8=%08X 3a4=%08X\n",
                         sTicks, node, static_cast<unsigned>(flag), node + 4u < PS2_RAM_SIZE ? peek32(node) : 0u,
                         peek32(0x003DB28Cu), peek32(0x003DB35Cu), peek32(0x003DB2C8u), peek32(0x003DB3A4u));
            if (gTolRuntimeInstance != nullptr)
            {
                const uint8_t *vram = gTolRuntimeInstance->memory().getGSVRAM();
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
                    const GS &gs = gTolRuntimeInstance->gs();
                    const GSFrameReg &f0 = gs.getContextFrame(0);
                    const GSFrameReg &f1 = gs.getContextFrame(1);
                    uint64_t dispfb2 = 0u;
                    std::memcpy(&dispfb2, &gTolRuntimeInstance->memory().gs().dispfb2, sizeof(dispfb2));
                    std::fprintf(stderr, "[titlevram] #%u ctxFbp=[%u,%u] dispfb2.fbp=%u\n", sTicks, f0.fbp, f1.fbp,
                                 static_cast<unsigned>(dispfb2 & 0x1FFu));
                }
            }
        }
    }

    void svc6Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gTolRuntimeInstance == nullptr)
        {
            gTolRuntimeInstance = runtime;
            gTolRdramBase = rdram;
        }
        static const bool env = std::getenv("TOL_TRACE_SVC6") != nullptr;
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
                                        static const bool env = std::getenv("TOL_TITLE_WAKE") != nullptr;
                                        static uint32_t sShown = 0u;
                                        // Thread 4's frame master (FUN_00198D50) parks the VSync thread (id 6) at
                                        // 0x198DC4 on every iteration. With the per-VBlank pump active that park
                                        // undoes the resume before thread 6 can run the slot-6 service, so skip
                                        // exactly that call site.
                                        if (env && tolTitlePhaseActive() && id == 6u &&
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
        static const bool env = std::getenv("TOL_TRACE_TITLE") != nullptr;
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
                                        static const bool env = std::getenv("TOL_TRACE_TITLE") != nullptr;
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
        static const bool env = std::getenv("TOL_TRACE_TITLE") != nullptr;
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
                static const bool env = std::getenv("TOL_TRACE_TITLE") != nullptr;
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
                static const bool env = std::getenv("TOL_TRACE_TITLE") != nullptr;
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
    // FIX (per-address): FUN_001A35F0's epilogue row (0x1A36A0). FUN_001A1498 calls it from the single site
    // 0x1A1524, so the only correct return address is 0x1A152C. At the opening film's end the shallow frame's
    // $ra slot at 0x1FFFF38 is clobbered (TOL_SLOT38 measured the slot holding 1 while frames are recycled and
    // 0xCDE/0xCFF at the failure), so `ld ra,0x8(sp)` returns to a small integer and the scheduler parks tid 1
    // with pc=0xCDx..0xExx. Restore the call site's continuation instead (same pattern as retChainEpilogueProbe).
    PS2Runtime::RecompiledFunction gMovieRetPrev = nullptr;
    uint32_t gMovieRetFixes = 0u;
    constexpr uint32_t kMovieRetEpiloguePc = 0x001A36A0u;
    constexpr uint32_t kMovieRetReturnPc = 0x001A152Cu;

    void movieRetRepair(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gMovieRetPrev != nullptr)
            gMovieRetPrev(rdram, ctx, runtime);
        // Only the main EE thread owns the shallow frame at 0x1FFFF30; the same interior slot is dispatched by
        // the CRI worker threads too, whose continuation is NOT 0x1A152C.
        if (runtime->eeScheduler().currentThreadId() != 1)
            return;
        if (ctx->pc < 0x00100000u || !runtime->hasFunction(ctx->pc))
        {
            if (++gMovieRetFixes <= 12u)
                std::fprintf(stderr, "[movieret] epilogue returned to 0x%08X -> 0x%08X (#%u)\n", ctx->pc,
                             kMovieRetReturnPc, gMovieRetFixes);
            ctx->pc = kMovieRetReturnPc;
            SET_GPR_U32(ctx, 31, kMovieRetReturnPc);
        }
    }

    // CRI/DVD service pump epilogues (FUN_00198260 / FUN_00198280 / FUN_00198210). Their saved-$ra words live
    // in guest stack slots that are reused by shallower frames when the scheduler re-dispatches the interior
    // continuation after a call-boundary preemption, so the epilogue row can load 1 (or another small integer)
    // and jump to it (measured: pc=ra=1 sp=0x423490 s0=0x49c790 in the 0x1B7688 slot-5 pump). Re-express the
    // epilogue with its known call-site continuation when the loaded word is not a dispatchable guest pc.
    uint32_t gCriPumpRetRepairs = 0u;

    void criPumpEpilogueRepair(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t returnPc,
                               const char *tag)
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
            ++gCriPumpRetRepairs;
            if (std::getenv("TOL_TRACE_CRIFIX") != nullptr && gCriPumpRetRepairs <= 16u)
                std::fprintf(stderr, "[crifix] %s sp=0x%08X slot -> 0x%08X (#%u)\n", tag, sp, returnPc,
                             gCriPumpRetRepairs);
        }
        SET_GPR_U32(ctx, 31, slot);
        SET_GPR_U32(ctx, 2, 0u);
        SET_GPR_U32(ctx, 29, sp + 0x10u);
        ctx->pc = slot;
    }

    void criPump260EpilogueFix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        criPumpEpilogueRepair(rdram, ctx, runtime, 0x00198240u, "0x198270");
    }
    void criPump280EpilogueFix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        criPumpEpilogueRepair(rdram, ctx, runtime, 0x00198248u, "0x198290");
    }
    void criPump210EpilogueFix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        criPumpEpilogueRepair(rdram, ctx, runtime, 0x00198250u, "0x198228");
    }

    void installCriPumpEpilogueFix(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x00198270u) != nullptr)
            runtime.replaceFunction(0x00198270u, &criPump260EpilogueFix);
        if (runtime.lookupFunction(0x00198290u) != nullptr)
            runtime.replaceFunction(0x00198290u, &criPump280EpilogueFix);
        if (runtime.lookupFunction(0x00198228u) != nullptr)
            runtime.replaceFunction(0x00198228u, &criPump210EpilogueFix);
    }

    void installMovieStreamReturnFix(PS2Runtime &runtime)
    {
        // TOL_TRACE_EE_THREADS_AFTERFILM: expose "the host film has ended" to the scheduler's thread table.
        static const bool sFilmEndedFn = [] {
            g_tolFilmEndedFn = []() { return gHostMovieEnded.load(std::memory_order_relaxed); };
            return true;
        }();
        (void)sFilmEndedFn;
        PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(kMovieRetEpiloguePc);
        if (prev == nullptr)
            return;
        gMovieRetPrev = prev;
        runtime.replaceFunction(kMovieRetEpiloguePc, &movieRetRepair);
        // Also cover a normal entry at the prologue (0x1A35F0): then the epilogue runs inline and never reaches
        // the wrapper above, but the same clobbered slot still produces a bad pc. Capture the entry $ra.
        if (PS2Runtime::RecompiledFunction entry = runtime.lookupFunction(0x001A35F0u))
        {
            static PS2Runtime::RecompiledFunction sEntryPrev = entry;
            runtime.replaceFunction(0x001A35F0u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        const uint32_t entryRa = GPR_U32(ctx, 31);
                                        sEntryPrev(rdram, ctx, runtime);
                                        if (runtime->eeScheduler().currentThreadId() != 1)
                                            return;
                                        if (ctx->pc < 0x00100000u || !runtime->hasFunction(ctx->pc))
                                        {
                                            const uint32_t target =
                                                (entryRa >= 0x00100000u && runtime->hasFunction(entryRa))
                                                    ? entryRa
                                                    : kMovieRetReturnPc;
                                            if (++gMovieRetFixes <= 12u)
                                                std::fprintf(stderr,
                                                             "[movieret] entry returned to 0x%08X -> 0x%08X (#%u)\n",
                                                             ctx->pc, target, gMovieRetFixes);
                                            ctx->pc = target;
                                            SET_GPR_U32(ctx, 31, target);
                                        }
                                    });
        }
        std::fprintf(stderr, "[movieret] return fix installed on 0x%08X\n", kMovieRetEpiloguePc);
    }

    // ---------------------------------------------------------------------------------------------------------
    // TOL_RETCHAIN: the main EE thread (tid=1, entry crt0) died with pc = ra = 0x38. The scheduler's dispatch ring
    // names 0x001B4458 (FUN_001B43E0's tail-jump epilogue) as the last non-zero pc, and that epilogue restores $ra
    // from its own frame slot at sp+0x18. Logging (a) the row's entry together with the value already sitting in the
    // slot it is about to write and (b) the epilogue's entry together with the slot it is about to load separates
    // "the caller passed a garbage $ra" from "the slot was never written / was clobbered". Both are table slots, so
    // replaceFunction intercepts every dispatch to them.
    PS2Runtime::RecompiledFunction gRetChainEntryPrev = nullptr;
    PS2Runtime::RecompiledFunction gRetChainEpiloguePrev = nullptr;
    // Pairing state: the epilogue dispatch only means anything if it belongs to the call the thunk just made, so
    // the thunk records (count, sp, tid) and the epilogue reports the most recent one.
    uint32_t gRetChainThunkCount = 0u;
    uint32_t gRetChainThunkSp = 0u;
    int32_t gRetChainThunkTid = 0;

    void retChainEntryProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool env = std::getenv("TOL_RETCHAIN") != nullptr;
        const uint32_t ra = GPR_U32(ctx, 31);
        const uint32_t sp = GPR_U32(ctx, 29);
        if (env)
        {
            static uint32_t shown = 0u;
            static uint32_t anomalies = 0u;
            const bool odd = ra < 0x00100000u;
            if (shown < 8u || (odd && anomalies < 24u))
            {
                ++shown;
                if (odd)
                {
                    ++anomalies;
                }
                // The prologue stores $ra at (sp-0x20)+0x18 == sp-0x08; a non-zero value there at entry means the
                // frame is being reused (i.e. the row was dispatched without its caller's frame).
                uint32_t lo = 0u;
                uint32_t hi = 0u;
                if (sp >= 0x00100008u && sp + 4u < PS2_RAM_SIZE)
                {
                    lo = runtime->Load32(rdram, ctx, sp - 8u);
                    hi = runtime->Load32(rdram, ctx, sp - 4u);
                }
                std::fprintf(stderr,
                             "[retchain] ENTRY 0x1B43E0 #%u ra=0x%08X sp=0x%08X pc=0x%08X futureSlot=%08X:%08X\n",
                             shown, ra, sp, ctx->pc, hi, lo);
            }
        }
        if (gRetChainEntryPrev != nullptr)
        {
            gRetChainEntryPrev(rdram, ctx, runtime);
        }
    }

    // FIX (per-address): 0x1B4458 is FUN_001B43E0's *tail-jump epilogue*
    //   ld s0,0(sp); ld s1,8(sp); ld s2,0x10(sp); ld ra,0x18(sp); j 0x1B6AD0; addiu sp,+0x20
    // and it is reached as a *resume* of the return point left by the checkpoint inside its `jal 0x1AC4F0`.
    // Measured: the row's frame at 0x01FFFF20 is intact (s0=0x39F780, s1=-1, s2=1 are this row's callers'
    // registers) but the $ra slot at 0x01FFFF38 no longer holds a return address - it holds 0x38 - because that
    // 8-byte slot is shared by *every* 0x20- or 0x40-byte frame built at this stack depth (FUN_001A35F0's and
    // FUN_001B4220's epilogues write it too), and the resume happens after later calls reused it. Restoring it
    // therefore jumps to pc 0x38 and the thread goes dormant.
    // The row has exactly one caller (FUN_001A1498) with two call sites, so the epilogue is re-expressed here:
    // restore s0/s1/s2 from the frame, restore $ra if it is still a plausible code address, and otherwise use the
    // unconditional call site's continuation (0x1A1548) and repair the slot so a re-entry sees a sane value.
    constexpr uint32_t kRetChainReturn = 0x001A1548u;
    constexpr uint32_t kRetChainTail = 0x001B6AD0u;

    void retChainEpilogueProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool env = std::getenv("TOL_RETCHAIN") != nullptr;
        const uint32_t sp = GPR_U32(ctx, 29);
        const bool frameValid = (sp >= 0x00100000u && sp + 0x1Cu < PS2_RAM_SIZE);
        uint32_t slot = 0u;
        if (frameValid)
        {
            slot = runtime->Load32(rdram, ctx, sp + 0x18u);
        }
        // A return address must be a dispatchable guest pc. A range test alone is not enough: the slot has also
        // been measured holding 0x0049C790, a heap pointer that sits inside the naive 0x00100000..0x00400000
        // window. The dense function table answers "is this guest code" exactly.
        const bool plausible = (slot >= 0x00100000u && slot < 0x00400000u && runtime->hasFunction(slot));
        if (env)
        {
            static uint32_t shown = 0u;
            if (shown < 12u || !plausible)
            {
                ++shown;
                std::fprintf(stderr,
                             "[retchain] EPILOGUE 0x1B4458 #%u tid=%d sp=0x%08X slot=0x%08X frame=%08X/%08X/%08X "
                             "thunk#=%u thunkSp=0x%08X%s\n",
                             shown, static_cast<int>(runtime->eeScheduler().currentThreadId()), sp, slot,
                             frameValid ? runtime->Load32(rdram, ctx, sp + 0x00u) : 0u,
                             frameValid ? runtime->Load32(rdram, ctx, sp + 0x08u) : 0u,
                             frameValid ? runtime->Load32(rdram, ctx, sp + 0x10u) : 0u, gRetChainThunkCount,
                             gRetChainThunkSp, plausible ? "" : " REPAIR");
            }
        }
        if (!frameValid)
        {
            // Not this row's frame at all: keep the generated body's behaviour for that case.
            if (gRetChainEpiloguePrev != nullptr)
            {
                gRetChainEpiloguePrev(rdram, ctx, runtime);
            }
            return;
        }

        SET_GPR_U64(ctx, 16, runtime->Load64(rdram, ctx, sp + 0x00u));
        SET_GPR_U64(ctx, 17, runtime->Load64(rdram, ctx, sp + 0x08u));
        SET_GPR_U64(ctx, 18, runtime->Load64(rdram, ctx, sp + 0x10u));

        uint32_t returnPc = slot;
        if (!plausible)
        {
            returnPc = kRetChainReturn;
            runtime->Store32(rdram, ctx, sp + 0x18u, returnPc);
            static uint32_t sRepairs = 0u;
            ++sRepairs;
            if (env && sRepairs <= 16u)
            {
                std::fprintf(stderr, "[retchain] REPAIR 0x1B4458 sp=0x%08X slot=0x%08X -> 0x%08X (#%u)\n", sp, slot,
                             returnPc, sRepairs);
            }
        }
        SET_GPR_U32(ctx, 31, returnPc);
        // The row's own tail-jump target (`j 0x1B6AD0`, i.e. a pass-through thunk to 0x1AD0B8).
        ctx->pc = kRetChainTail;
    }

    PS2Runtime::RecompiledFunction gRetChainThunkPrev = nullptr;

    // FIX (per-address, session 204): 0x19A9C0 is the tail-call thunk
    //   addiu sp,-0x10 ; sd ra,0(sp) ; ld ra,0(sp) ; j 0x1B43E0 ; addiu sp,+0x10 (delay)
    // entered from FUN_001A1498 at 0x1A1540 / 0x1A155C with $ra = 0x1A1548 / 0x1A1564.
    // FUN_001B43E0's tail-jump epilogue (0x1B4458) restores $ra from the 8-byte slot at 0x01FFFF38, which
    // every 0x20/0x40-byte frame built at that depth also writes, so on the normal (non-resume) path it can
    // hold a small integer instead of a return address. Measured: $pc and $ra leave the chain as 0x35 (0x38
    // in an earlier run). dispatchGuestBranch returns `ctx->pc == fallthroughPc`, which is then false, so
    // the generated caller executes `if (!dispatchGuestBranch(...)) return;` and unwinds with $pc = 0x35;
    // the EE scheduler dispatches that pc, reports [guest-branch:missing-target] and parks the thread
    // dormant. In the port this killed main thread tid=1 immediately after the unit-1 fade loop's 64th
    // yield - which is why the unit tail never ran (no scene start, no second fade, no movie, no IPU).
    // The thunk is a pure tail call (`j 0x1B43E0`), so its caller's continuation is exactly the $ra it was
    // entered with: restoring that value is exact, not a guess. A legitimate diversion (tail jump /
    // coroutine yield) always leaves a dispatchable guest pc, so it is never touched.
    void retChainThunkProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool env = std::getenv("TOL_RETCHAIN") != nullptr;
        const uint32_t savedRa = GPR_U32(ctx, 31);
        const uint32_t savedPc = ctx->pc;
        if (env)
        {
            const uint32_t ra = GPR_U32(ctx, 31);
            const uint32_t sp = GPR_U32(ctx, 29);
            const int tid = static_cast<int>(runtime->eeScheduler().currentThreadId());
            ++gRetChainThunkCount;
            const bool firstOfDepth = (sp != gRetChainThunkSp || tid != gRetChainThunkTid);
            gRetChainThunkSp = sp;
            gRetChainThunkTid = tid;
            static uint32_t shown = 0u;
            if (shown < 8u || firstOfDepth)
            {
                ++shown;
                std::fprintf(stderr,
                             "[retchain] THUNK 0x19A9C0 #%u tid=%d ra=0x%08X sp=0x%08X pc=0x%08X%s\n",
                             gRetChainThunkCount, tid, ra, sp, ctx->pc, firstOfDepth ? " NEWDEPTH" : "");
            }
            // The thunk forwards $ra unchanged into FUN_001B43E0, and the only two call sites are 0x1A1540 and
            // 0x1A155C, so $ra must be 0x1A1548 or 0x1A1564. Anything else is what the prologue would store into
            // the frame slot, so it names the corruption at its source.
            static uint32_t anomalies = 0u;
            if (ra != 0x001A1548u && ra != 0x001A1564u && anomalies < 24u)
            {
                ++anomalies;
                std::fprintf(stderr,
                             "[retchain] THUNK-RA-ANOMALY #%u tid=%d ra=0x%08X sp=0x%08X pc=0x%08X\n",
                             gRetChainThunkCount, tid, ra, sp, ctx->pc);
            }
        }
        if (gRetChainThunkPrev != nullptr)
        {
            gRetChainThunkPrev(rdram, ctx, runtime);
        }
        // Repair the clobbered continuation (see the comment above the function).
        if (ctx->pc != savedRa && !runtime->hasFunction(ctx->pc))
        {
            if (env)
            {
                static uint32_t sFixed = 0u;
                if (++sFixed <= 16u)
                {
                    std::fprintf(stderr,
                                 "[retchain] CONTINUATION-FIX #%u pc=0x%08X ra=0x%08X -> pc=ra=0x%08X "
                                 "(entry pc=0x%08X)\n",
                                 sFixed, ctx->pc, GPR_U32(ctx, 31), savedRa, savedPc);
                }
            }
            ctx->pc = savedRa;
            SET_GPR_U32(ctx, 31, savedRa);
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // MOVIE-PHASE probe (TOL_TRACE_MOVIE=1). FUN_002055B0 is the loop the port sits in after the three logo
    // cards: each pass calls vtable[+8] and vtable[+0xC] on the object held in *(gp-0x78D4), renders, yields,
    // then polls its own TCB status byte (+0x1F2) and FUN_00153010(0) bit 3, for at most 0x385 iterations.
    // Nothing in the 0x12xxxx MPEG cluster runs there, so the object and its vtable name what the loop is
    // actually driving (and what it is NOT driving).
    PS2Runtime::RecompiledFunction gMovieLoopPrev = nullptr;
    // Set by loaderBuildProbe once 0x206000 has installed the movie-phase loader vtable 0x3D47D0.
    // This is the "the logo cards are over, the opening movie starts" moment: measured in the port, the last
    // card draw is composed frame 62 and this is set immediately after it (the reference switches to the
    // movie vtable at t=19.68 s, right after the cards). Atomic because the host movie worker waits on it.
    std::atomic<bool> gMovieLoaderBuilt{false};

    void movieLoopProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // TOL_SKIP_MOVIE_HOLD=N: debug override. 0x2055B0 waits for the movie thread's TCB status (+0x1F2,
        // 0x407B92) to become 1; the decoder never runs, so it times out after 901 iterations and re-enters.
        // Setting the byte to 1 after N iterations takes the loop's normal exit (0x2057E4 -> 0x205758) so the
        // title/menu and the pad can be tested. Skipping the movie is test-only; the reference plays it.
        static const bool sSkipHold = std::getenv("TOL_SKIP_MOVIE_HOLD") != nullptr;
        if (sSkipHold)
        {
            // Debug: mark every green TCB as "movie done" before the loop's first status check, so the normal
            // exit (0x2057E4 -> 0x205818 -> create next scene) runs instead of the 901-frame timeout.
            static const uint32_t kTcbs[6] = {0x00407160u, 0x00407370u, 0x00407580u,
                                              0x00407790u, 0x004079A0u, 0x00407BB0u};
            for (uint32_t t = 0u; t < 6u; ++t)
            {
                runtime->Store8(rdram, ctx, kTcbs[t] + 0x1F2u, 1u);
            }
            std::fprintf(stderr, "[movie] SKIP-HOLD: +1F2=1 on all TCBs at 0x2055B0 entry\n");
        }
        // Reference never dispatches 0x2055B0. Once the movie loader exists, this fallback wait node is
        // redirected to the reference's movie-phase update (0x206310) for this frame. Only for the one object
        // the reference uses: redirecting another node would call 0x206310 with the wrong object and clobber
        // its +0x10 vtable slot.
        const uint32_t redirectObj = GPR_U32(ctx, 4);
        if (gMovieLoaderBuilt && redirectObj == 0x0063D890u &&
            std::getenv("TOL_FALLBACK_REDIRECT") != nullptr)
        {
            PS2Runtime::RecompiledFunction update = runtime->lookupFunction(0x00206310u);
            if (update != nullptr)
            {
                ctx->pc = 0x00206310u;
                update(rdram, ctx, runtime);
                if (redirectObj >= 0x00100000u && redirectObj + 0x14u < PS2_RAM_SIZE)
                {
                    runtime->Store32(rdram, ctx, redirectObj + 0x10u, 0x003D47D0u);
                }
                return;
            }
        }
        static const bool env = std::getenv("TOL_TRACE_MOVIE") != nullptr;
        static uint32_t sN = 0u;
        ++sN;
        if (env)
        {
            const uint32_t gp = GPR_U32(ctx, 28);
            const uint32_t objAddr = gp + static_cast<uint32_t>(static_cast<int32_t>(-0x78D4));
            const uint32_t obj = runtime->Load32(rdram, ctx, objAddr);
            const uint32_t vt = (obj != 0u && obj + 0x40u <= PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, obj) : 0u;
            if (sN <= 2u)
            {
                std::fprintf(stderr,
                             "[movie] ENTER #%u a0=0x%08X gp=0x%08X objAddr=0x%08X obj=0x%08X vtable=0x%08X "
                             "ra=0x%08X callSiteWords=%08X %08X %08X %08X\n",
                             sN, GPR_U32(ctx, 4), gp, objAddr, obj, vt, GPR_U32(ctx, 31),
                             GPR_U32(ctx, 31) >= 0x10u ? runtime->Load32(rdram, ctx, GPR_U32(ctx, 31) - 0x10u) : 0u,
                             GPR_U32(ctx, 31) >= 0xCu ? runtime->Load32(rdram, ctx, GPR_U32(ctx, 31) - 0xCu) : 0u,
                             GPR_U32(ctx, 31) >= 0x8u ? runtime->Load32(rdram, ctx, GPR_U32(ctx, 31) - 0x8u) : 0u,
                             GPR_U32(ctx, 31) >= 0x4u ? runtime->Load32(rdram, ctx, GPR_U32(ctx, 31) - 0x4u) : 0u);
                if (vt != 0u && vt + 0x40u <= PS2_RAM_SIZE)
                {
                    std::fprintf(stderr, "[movie] vtable 0x%08X:", vt);
                    for (uint32_t i = 0u; i < 12u; ++i)
                    {
                        std::fprintf(stderr, " %u:0x%08X", i * 4u, runtime->Load32(rdram, ctx, vt + i * 4u));
                    }
                    std::fprintf(stderr, "\n");
                }
                // 0x204690 waits (via 0x165420 -> 0x1521C0) for an EE thread's +0x1F0 to become 1 before it
                // takes the 0x2073A0/0x206000 path that installs vtable 0x3D47D0. Dump the TCB table state so
                // the port's status encoding can be compared with the reference's.
                for (uint32_t slot = 0; slot < 6u; ++slot)
                {
                    const uint32_t tcb = 0x00407160u + slot * 0x210u;
                    std::fprintf(stderr,
                                 "[movie] tcb%u=0x%08X st1F0=%u ch1F1=%u alive1AC=%u id200=0x%08X pc1B4=0x%08X ra1A8=0x%08X\n",
                                 slot, tcb, static_cast<unsigned>(runtime->Load8(rdram, ctx, tcb + 0x1F0u)),
                                 static_cast<unsigned>(runtime->Load8(rdram, ctx, tcb + 0x1F1u)),
                                 runtime->Load32(rdram, ctx, tcb + 0x1ACu),
                                 runtime->Load32(rdram, ctx, tcb + 0x200u),
                                 runtime->Load32(rdram, ctx, tcb + 0x1B4u),
                                 runtime->Load32(rdram, ctx, tcb + 0x1A8u));
                }
                // The movie object handed in by the caller (a0) and its fields that look like a stream handle.
                if (GPR_U32(ctx, 4) != 0u && GPR_U32(ctx, 4) + 0x40u <= PS2_RAM_SIZE)
                {
                    const uint32_t a0 = GPR_U32(ctx, 4);
                    std::fprintf(stderr, "[movie] a0[0..0x20]: 0x%08X 0x%08X 0x%08X 0x%08X 0x%08X 0x%08X 0x%08X 0x%08X\n",
                                 runtime->Load32(rdram, ctx, a0 + 0x00u), runtime->Load32(rdram, ctx, a0 + 0x04u),
                                 runtime->Load32(rdram, ctx, a0 + 0x08u), runtime->Load32(rdram, ctx, a0 + 0x0Cu),
                                 runtime->Load32(rdram, ctx, a0 + 0x10u), runtime->Load32(rdram, ctx, a0 + 0x14u),
                                 runtime->Load32(rdram, ctx, a0 + 0x18u), runtime->Load32(rdram, ctx, a0 + 0x1Cu));
                }
            }
        }
        if (gMovieLoopPrev != nullptr)
        {
            gMovieLoopPrev(rdram, ctx, runtime);
        }
        static uint32_t sExits = 0u;
        ++sExits;
        std::fprintf(stderr, "[movie] EXIT #%u pc=0x%08X ra=0x%08X\n", sExits, ctx->pc, GPR_U32(ctx, 31));
    }

    // Per-iteration sampler: FUN_00204ED0 is `jal 0x204ED0` at 0x20579C, once per loop pass, so it sees the
    // object AFTER FUN_002055B0 has initialised it (at ENTER the global still holds the previous value - the
    // first call measured null, which is why the entry-only dump is not enough).
    PS2Runtime::RecompiledFunction gMovieFramePrev = nullptr;

    // Diagnostic: FUN_00262870(app, in0, flags, in3) only reaches the picture-slot setup (FUN_00263008) and the
    // draw (FUN_00264AE8) when `flags & 0x4C` is non-zero. `flags` is FUN_002620D8's second out-word, the
    // CRI/Sofdec decoder state. Probe the entry argument so the port's decoder state can be compared with the
    // reference (which draws at flags=4).
    PS2Runtime::RecompiledFunction gMovieFrameUpdatePrev = nullptr;
    void movieFrameUpdateProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sN = 0u;
        ++sN;
        if (std::getenv("TOL_MOVIE_FLAGS") != nullptr)
        {
            const uint32_t app = GPR_U32(ctx, 4);
            uint32_t idx = 0xFFFFFFFFu, entry = 0u, e4 = 0u, e14 = 0u;
            if (app >= 0x00100000u && app + 0x1C80u <= PS2_RAM_SIZE)
            {
                idx = runtime->Load32(rdram, ctx, app + 0x1C78u);
                if (idx < 32u)
                {
                    const uint32_t rec = app + 0x1280u + idx * 0x74u;
                    if (rec + 0x18u <= PS2_RAM_SIZE)
                    {
                        entry = runtime->Load32(rdram, ctx, rec);
                        e4 = runtime->Load32(rdram, ctx, rec + 4u);
                        e14 = runtime->Load32(rdram, ctx, rec + 0x14u);
                    }
                }
            }
            std::fprintf(stderr,
                         "[mflags] #%u app=0x%08X arg0=0x%08X flags=0x%08X arg3=0x%08X gate=%u idx=%u entry=0x%08X "
                         "e4=0x%08X e14=0x%08X\n",
                         sN, app, GPR_U32(ctx, 5), GPR_U32(ctx, 6), GPR_U32(ctx, 7),
                         (GPR_U32(ctx, 6) & 0x4Cu) != 0u ? 1u : 0u, idx, entry, e4, e14);
            // The decoder object the channel slot points at (reference: 0x003B1998). Dump its leading words
            // once so the port's decoder state can be compared with the reference dump.
            if (sN <= 2u && e14 >= 0x00100000u && e14 + 0x28u <= PS2_RAM_SIZE)
            {
                std::fprintf(stderr, "[mflags] dec 0x%08X:", e14);
                for (uint32_t i = 0u; i < 10u; ++i)
                {
                    std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, e14 + i * 4u));
                }
                std::fprintf(stderr, "\n");
                // +0x1C is the bitstream input buffer (reference: 0x0063E1A0). Dump its head and a coarse
                // non-zero count so "no .SFD payload reached the decoder" is a measured fact, not a guess.
                const uint32_t buf = runtime->Load32(rdram, ctx, e14 + 0x1Cu);
                if (buf >= 0x00100000u && buf + 0x1000u <= PS2_RAM_SIZE)
                {
                    uint32_t nz = 0u;
                    for (uint32_t i = 0u; i < 0x400u; ++i)
                    {
                        if (runtime->Load32(rdram, ctx, buf + i * 4u) != 0u)
                            ++nz;
                    }
                    std::fprintf(stderr, "[mflags] buf 0x%08X nz=%u/1024:", buf, nz);
                    for (uint32_t i = 0u; i < 8u; ++i)
                    {
                        std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, buf + i * 4u));
                    }
                    std::fprintf(stderr, "\n");
                }
            }
        }
        if (gMovieFrameUpdatePrev != nullptr)
        {
            gMovieFrameUpdatePrev(rdram, ctx, runtime);
        }
    }

    // Diagnostics for the app subsystem-state table at app+0x9A0 (slot 5 == app+0x9B4, the stream-readiness
    // word). FUN_0026B520(app, index, value) is the setter; FUN_0026B6E8(app, index) the getter.
    PS2Runtime::RecompiledFunction gSlotSetPrev = nullptr;
    PS2Runtime::RecompiledFunction gSlotGetPrev = nullptr;
    bool slot5Trace()
    {
        static const bool on = std::getenv("TOL_SLOT5") != nullptr;
        return on;
    }
    void slotSetProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t app = GPR_U32(ctx, 4);
        const uint32_t idx = GPR_U32(ctx, 5);
        const uint32_t val = GPR_U32(ctx, 6);
        const uint32_t ra = GPR_U32(ctx, 31);
        static uint32_t sSetCalls = 0u;
        if (slot5Trace())
        {
            ++sSetCalls;
            if (idx == 5u || idx == 2u || idx == 6u || sSetCalls <= 40u)
            {
                std::fprintf(stderr, "[slot5] set #%u idx=%u val=%u ra=0x%08X\n", sSetCalls, idx, val, ra);
            }
        }
        if (gSlotSetPrev != nullptr)
        {
            gSlotSetPrev(rdram, ctx, runtime);
        }
    }
    void slotGetProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t app = GPR_U32(ctx, 4);
        const uint32_t idx = GPR_U32(ctx, 5);
        static bool sDumped = false;
        if (slot5Trace() && idx == 5u && !sDumped && app >= 0x00100000u && app + 0x9C4u <= PS2_RAM_SIZE)
        {
            sDumped = true;
            std::fprintf(stderr, "[slot5] block app+0x9A0:");
            for (uint32_t i = 0u; i < 9u; ++i)
            {
                std::fprintf(stderr, " [%u]=%u", i, runtime->Load32(rdram, ctx, app + 0x9A0u + i * 4u));
            }
            std::fprintf(stderr, " (ra=0x%08X)\n", GPR_U32(ctx, 31));
        }
        if (gSlotGetPrev != nullptr)
        {
            gSlotGetPrev(rdram, ctx, runtime);
        }
        if (slot5Trace() && idx == 5u)
        {
            std::fprintf(stderr, "[slot5] get idx=5 -> %u ra=0x%08X\n", GPR_U32(ctx, 2), GPR_U32(ctx, 31));
        }
    }

    extern uint32_t gMovieObj; // defined with the 0x268570 probe below

    void movieFrameProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sN = 0u;
        ++sN;
        // TOL_SKIP_MOVIE_HOLD=N (debug): 0x204ED0 is one iteration of the 0x2055B0 wait loop. After N frames,
        // set the current green TCB's +0x1F2 to 1, which is the loop's normal exit condition (0x2057E4).
        static const int sSkip = [] {
            const char *v = std::getenv("TOL_SKIP_MOVIE_HOLD");
            return v != nullptr ? std::atoi(v) : 0;
        }();
        // Debug skip: the 0x2055B0 loop exits the big wait when the CURRENT green TCB's +0x1F2 is 1
        // (0x2057E4). Which TCB is current changes across the yield, so mark all six.
        if (sSkip > 0 && sN >= static_cast<uint32_t>(sSkip))
        {
            static const uint32_t kTcbs[6] = {0x00407160u, 0x00407370u, 0x00407580u,
                                              0x00407790u, 0x004079A0u, 0x00407BB0u};
            for (uint32_t t = 0u; t < 6u; ++t)
            {
                runtime->Store8(rdram, ctx, kTcbs[t] + 0x1F2u, 1u);
            }
            if (sN == static_cast<uint32_t>(sSkip))
            {
                std::fprintf(stderr, "[movie] SKIP-HOLD: set +1F2=1 on all TCBs at frame %u\n", sN);
            }
        }
        // HOLD PUMP (default on, TOL_NO_HOLD_PUMP disables). The reference runs the app-frame service pump
        // 0x1B7688 every frame; that pump -> 0x259500 -> ... -> 0x267CA0 is what decodes the movie. Here the
        // main thread is inside this hold loop, so queue the frame pump (0x19A080) once per iteration and let
        // the scheduler run it at the next checkpoint. This is the same queued-invocation contract as
        // frameStartFix (sp=ra=0, because the pump chain is emitted as direct C++ tail calls).
        // TOL_HOLD_PHASE test: the next-phase initializer 0x2533D0 registers the scene/movie service callbacks
        // into 0x49C6A0 (via 0x1B7378) and is what the reference runs after the cards. The port never reaches
        // it, so the service table is empty and the frame pump has nothing to call. Invoke it once at the hold.
        if (std::getenv("TOL_HOLD_PHASE") != nullptr && sN == 1u)
        {
            if (runtime->lookupFunction(0x002533D0u) != nullptr)
            {
                GuestInvocation invocation{};
                invocation.kind = GuestInvocationKind::Interrupt;
                invocation.context = *ctx;
                invocation.context.pc = 0x002533D0u;
                SET_GPR_U32(&invocation.context, 4, 0x0063D890u);
                SET_GPR_U32(&invocation.context, 29, 0u);
                SET_GPR_U32(&invocation.context, 31, 0u);
                runtime->eeScheduler().queueInvocation(std::move(invocation));
                std::fprintf(stderr, "[movie] HOLD-PHASE: queued 0x2533D0(a0=0x63D890)\n");
            }
        }
        static const bool sHoldPump = std::getenv("TOL_NO_HOLD_PUMP") == nullptr;
        if (sHoldPump && std::getenv("TOL_TRACE_HOLD_PUMP") != nullptr && (sN == 1u || sN == 15u))
        {
            {
                const uint32_t dumpState =
                    (gMovieObj >= 0x00100000u && gMovieObj + 0x1C74u < PS2_RAM_SIZE)
                        ? runtime->Load32(rdram, ctx, gMovieObj + 0x1C70u)
                        : 0u;
                const uint32_t dumpPic =
                    (dumpState >= 0x00100000u && dumpState + 0x16Cu < PS2_RAM_SIZE)
                        ? runtime->Load32(rdram, ctx, dumpState + 0x168u)
                        : 0u;
                std::fprintf(stderr,
                             "[pump] frame %u table: mode3B9A0C=%u flag3942C4=%u state3B9A34=%u "
                             "scene3BB060=0x%08X state=0x%08X pic168=%u pic16C=%u\n",
                             sN, runtime->Load32(rdram, ctx, 0x003B9A0Cu),
                             runtime->Load32(rdram, ctx, 0x003942C4u),
                             runtime->Load32(rdram, ctx, 0x003B9A34u),
                             runtime->Load32(rdram, ctx, 0x003BB060u), dumpState, dumpPic,
                             (dumpState >= 0x00100000u && dumpState + 0x170u < PS2_RAM_SIZE)
                                 ? runtime->Load32(rdram, ctx, dumpState + 0x16Cu)
                                 : 0u);
                std::fprintf(stderr, "[pump] service table 0x49C6A0 (6 slots per index):\n");
                for (uint32_t idx = 0u; idx < 6u; ++idx)
                {
                    const uint32_t base = 0x0049C6A0u + idx * 48u;
                    std::fprintf(stderr, "[pump] idx%u:", idx);
                    for (uint32_t s = 0u; s < 6u; ++s)
                    {
                        const uint32_t fn = runtime->Load32(rdram, ctx, base + s * 8u);
                        const uint32_t arg = runtime->Load32(rdram, ctx, base + s * 8u + 4u);
                        std::fprintf(stderr, " %08X/%08X", fn, arg);
                    }
                    std::fprintf(stderr, "\n");
                }
            }
        }
        if (sHoldPump)
        {
            static auto sLastPump = std::chrono::steady_clock::time_point{};
            static uint32_t sPumps = 0u;
            static const auto sPumpPeriodMs = [] {
                const char *v = std::getenv("TOL_HOLD_PUMP_MS");
                const int parsed = v != nullptr ? std::atoi(v) : 0;
                return parsed > 0 ? parsed : 4;
            }();
            const auto nowPump = std::chrono::steady_clock::now();
            if (sLastPump.time_since_epoch().count() == 0 ||
                nowPump - sLastPump >= std::chrono::milliseconds(sPumpPeriodMs))
            {
                sLastPump = nowPump;
                if (runtime->lookupFunction(0x0019A080u) != nullptr)
                {
                    GuestInvocation invocation{};
                    invocation.kind = GuestInvocationKind::Interrupt;
                    invocation.context = *ctx;
                    invocation.context.pc = 0x0019A080u;
                    SET_GPR_U32(&invocation.context, 29, 0u);
                    SET_GPR_U32(&invocation.context, 31, 0u);
                    runtime->eeScheduler().queueInvocation(std::move(invocation));
                    // TEST: slot 0 of index 5 (0x198230, the CRI server pump) does not return, so the table
                    // loop never reaches slot 1 (0x259480). Queue slot 1 directly to test the movie chain with
                    // its registered argument (0).
                    // TEST: the reference has [0x3B9A10+0x24] (0x3B9A34) == 0 while the port has 1; 0x259AD8
                    // returns that word and 0x259848 skips 0x2598E8 when it equals the entry state. Clear it.
                    if (std::getenv("TOL_HOLD_CLEAR24") != nullptr)
                    {
                        runtime->Store32(rdram, ctx, 0x003B9A34u, 0u);
                    }
                    // TEST: 0x268570 consumes movieObject+0x44 (pending) and switches on +0x48 (state 2..4).
                    // The reference movie object is [device+0x40] with state 4; queue the update with those set.
                    if (std::getenv("TOL_HOLD_MOVIEOBJ") != nullptr)
                    {
                        const uint32_t dev = runtime->Load32(rdram, ctx, 0x003BB060u);
                        if (dev >= 0x00100000u && dev + 0x44u < PS2_RAM_SIZE)
                        {
                            const uint32_t mov = runtime->Load32(rdram, ctx, dev + 0x40u);
                            if (mov >= 0x00100000u && mov + 0x50u < PS2_RAM_SIZE)
                            {
                                runtime->Store32(rdram, ctx, mov + 0x44u, 1u);
                                runtime->Store32(rdram, ctx, mov + 0x48u, 4u);
                            }
                        }
                    }
                    // TEST: drive the movie update 0x264AE8(a0=movieObj) every pump, bypassing the 0x262870
                    // command state machine. 0x264AE8 is the caller of 0x267CA0 (decode).
                    if (std::getenv("TOL_FIX_570") != nullptr && gMovieObj >= 0x00100000u &&
                        gMovieObj < PS2_RAM_SIZE)
                    {
                        const uint32_t state = runtime->Load32(rdram, ctx, gMovieObj + 0x1C70u);
                        const bool stateOk = state >= 0x00100000u && state + 0x200u < PS2_RAM_SIZE;
                        uint32_t picCount = stateOk ? runtime->Load32(rdram, ctx, state + 0x168u) : 0u;
                        // TOL_SLOT_COPY: Phase-3 fallback. The reference player state at +0x160 carries the
                        // codec mode, the picture count (2) and two 0xDC picture slots. The heap addresses match
                        // the reference, so copy that block once instead of blocking in the bitstream parser.
                        if (std::getenv("TOL_SLOT_COPY") != nullptr && stateOk && picCount == 0u)
                        {
                            static bool sLoaded = false;
                            static uint8_t sBlock[0x1E0] = {};
                            static size_t sLen = 0u;
                            if (!sLoaded)
                            {
                                sLoaded = true;
                                const char *path = std::getenv("TOL_SLOT_FILE");
                                if (path == nullptr)
                                    path = "logs/ref_slots/movie_slots.bin";
                                std::ifstream f(path, std::ios::binary);
                                if (f)
                                {
                                    f.read(reinterpret_cast<char *>(sBlock), sizeof(sBlock));
                                    sLen = static_cast<size_t>(f.gcount());
                                }
                                std::fprintf(stderr, "[pic] slot block %s: %zu bytes\n", path, sLen);
                            }
                            if (sLen == sizeof(sBlock))
                            {
                                for (size_t i = 0u; i < sLen; ++i)
                                {
                                    runtime->Store8(rdram, ctx, state + 0x160u + static_cast<uint32_t>(i),
                                                    sBlock[i]);
                                }
                                // The snapshot was taken with both picture slots in use (movie playing).
                                // Free slot 1 (state+0x16C+0xDC) so 0x266540 can hand it out; its buffer
                                // fields stay from the reference.
                                runtime->Store32(rdram, ctx, state + 0x16Cu + 0xDCu, 0u);
                                runtime->Store32(rdram, ctx, state + 0x16Cu + 0xDCu + 4u, 0u);
                                picCount = runtime->Load32(rdram, ctx, state + 0x168u);
                                std::fprintf(stderr,
                                             "[pic] copied slots: count=%u first16C=%u mode160=%u ptr30=0x%08X\n",
                                             picCount, runtime->Load32(rdram, ctx, state + 0x16Cu),
                                             runtime->Load32(rdram, ctx, state + 0x160u),
                                             runtime->Load32(rdram, ctx, state + 0x30u));
                            }
                        }
                        // TOL_RING_PRELOAD: option-2 test. The CRI ring at 0x926100..0xA3E140 is normally
                        // refilled by the IOP; preload one ring-sized chunk of the real MOVIE.AFS member and
                        // start IPU_TO (DMA channel 4, 0x1000B400) so 0x1296B8 reads real bits from IPU_TOP.
                        if (std::getenv("TOL_RING_PRELOAD") != nullptr && stateOk && picCount > 0u)
                        {
                            static bool sRingDone = false;
                            if (!sRingDone)
                            {
                                sRingDone = true;
                                const char *path = std::getenv("TOL_RING_FILE");
                                if (path == nullptr)
                                    path = "logs/ref_slots/movie_chunk.bin";
                                std::ifstream f(path, std::ios::binary);
                                std::vector<uint8_t> chunk((std::istreambuf_iterator<char>(f)),
                                                           std::istreambuf_iterator<char>());
                                constexpr uint32_t kRing = 0x00926100u;
                                if (!chunk.empty() && chunk.size() <= 0x02000000u - kRing)
                                {
                                    std::memcpy(rdram + kRing, chunk.data(), chunk.size());
                                    runtime->Store32(rdram, ctx, 0x003B9A34u, 0u);
                                    runtime->Store32(rdram, ctx, state + 0x34u,
                                                     kRing + static_cast<uint32_t>(chunk.size()));
                                    runtime->Store32(rdram, ctx, 0x1000B410u, kRing); // D4 MADR
                                    runtime->Store32(rdram, ctx, 0x1000B420u,
                                                     static_cast<uint32_t>(chunk.size() / 16u)); // D4 QWC
                                    runtime->Store32(rdram, ctx, 0x1000B400u, 0x00000100u); // D4 CHCR STR
                                    std::fprintf(stderr,
                                                 "[ring] preloaded %zu bytes at 0x%08X, DMA4 madr=0x%08X qwc=%zu\n",
                                                 chunk.size(), kRing, kRing, chunk.size() / 16u);
                                }
                                else
                                {
                                    std::fprintf(stderr, "[ring] preload failed (%zu bytes, %s)\n", chunk.size(),
                                                 path);
                                }
                            }
                        }
                        // TOL_IPU_HOST_STREAM: option-2 final form. Open the real MOVIE.AFS member on the host
                        // and let IPU_TO (channel 4) pull it sequentially, so the decoder gets a continuous
                        // bitstream even though the port's IOP-side CRI reader never fills RDRAM.
                        if (std::getenv("TOL_IPU_HOST_STREAM") != nullptr && stateOk)
                        {
                            static bool sHostStarted = false;
                            if (!sHostStarted)
                            {
                                sHostStarted = true;
                                const char *path = std::getenv("TOL_IPU_HOST_FILE");
                                if (path == nullptr)
                                    path = "data/CD/AFS/MOVIE.AFS";
                                unsigned long long off = 0x800ull;
                                if (const char *o = std::getenv("TOL_IPU_HOST_OFFSET"))
                                    off = std::strtoull(o, nullptr, 0);
                                unsigned long long len = 0ull;
                                if (const char *l = std::getenv("TOL_IPU_HOST_LENGTH"))
                                    len = std::strtoull(l, nullptr, 0);
                                ps2x::ipu::host_stream_open(path, off, len);
                                runtime->Store32(rdram, ctx, 0x1000B410u, 0x00926100u); // D4 MADR (unused in host mode)
                                runtime->Store32(rdram, ctx, 0x1000B420u, 0x00004000u); // D4 QWC: 256 KiB chunk
                                runtime->Store32(rdram, ctx, 0x1000B400u, 0x00000100u); // D4 CHCR STR
                                std::fprintf(stderr, "[ipu-feed] host stream %s off=0x%llx\n", path, off);
                            }
                            static unsigned sFeedN = 0;
                            ++sFeedN;
                            // The game may clear STR once it thinks the transfer ended; re-arm so the host
                            // stream keeps the decoder fed.
                            if ((sFeedN % 120u) == 0u)
                            {
                                const uint32_t chcr = runtime->Load32(rdram, ctx, 0x1000B400u);
                                if ((chcr & 0x100u) == 0u)
                                {
                                    runtime->Store32(rdram, ctx, 0x1000B410u, 0x00926100u);
                                    runtime->Store32(rdram, ctx, 0x1000B420u, 0x00004000u);
                                    runtime->Store32(rdram, ctx, 0x1000B400u, 0x00000100u);
                                    std::fprintf(stderr, "[ipu-feed] #%u re-armed D4 (chcr was 0x%08X)\n", sFeedN, chcr);
                                }
                            }
                            if ((sFeedN % 100u) == 0u)
                            {
                                const uint32_t bp = ps2x::ipu::read_reg(0x10003020u);
                                const uint32_t chcr = runtime->Load32(rdram, ctx, 0x1000B400u);
                                const uint32_t madr = runtime->Load32(rdram, ctx, 0x1000B410u);
                                const uint32_t qwc = runtime->Load32(rdram, ctx, 0x1000B420u);
                                std::fprintf(stderr,
                                             "[ipu-feed] #%u bp=0x%08X ifc=%u fp=%u chcr=0x%08X madr=0x%08X "
                                             "qwc=%u cmds=%llu host=%d\n",
                                             sFeedN, bp, (bp >> 8) & 0xFFu, (bp >> 16) & 0xFFu, chcr, madr,
                                             qwc, (unsigned long long)ps2x::ipu::command_count(),
                                             ps2x::ipu::host_stream_active() ? 1 : 0);
                            }
                        }
                        // TOL_PIC_SETUP: if the player has no picture slots, run the sequence-header parser
                        // (0x12B290, reached in the reference via 0x12BA38) on the player state once, instead
                        // of the decode. It sets +0x160/+0x164/+0x168/+0x16C from the stream header.
                        if (std::getenv("TOL_PIC_SETUP") != nullptr && std::getenv("TOL_SLOT_COPY") == nullptr &&
                            stateOk && picCount == 0u && runtime->lookupFunction(0x0012B290u) != nullptr)
                        {
                            GuestInvocation pic{};
                            pic.kind = GuestInvocationKind::Interrupt;
                            pic.context = *ctx;
                            pic.context.pc = 0x0012B290u;
                            SET_GPR_U32(&pic.context, 4, state);
                            SET_GPR_U32(&pic.context, 29, 0u);
                            SET_GPR_U32(&pic.context, 31, 0u);
                            runtime->eeScheduler().queueInvocation(std::move(pic));
                            static uint32_t sPicCalls = 0u;
                            if (++sPicCalls <= 8u || (sPicCalls % 50u) == 0u)
                            {
                                std::fprintf(stderr,
                                             "[pic] queue 0x12B290(state=0x%08X) #%u count=%u "
                                             "mode160=%u mode164=%u first16C=%u\n",
                                             state, sPicCalls, picCount,
                                             runtime->Load32(rdram, ctx, state + 0x160u),
                                             runtime->Load32(rdram, ctx, state + 0x164u),
                                             runtime->Load32(rdram, ctx, state + 0x16Cu));
                            }
                        }
                        else if (runtime->lookupFunction(0x00264AE8u) != nullptr)
                        {
                            GuestInvocation mv{};
                            mv.kind = GuestInvocationKind::Interrupt;
                            mv.context = *ctx;
                            mv.context.pc = 0x00264AE8u;
                            SET_GPR_U32(&mv.context, 4, gMovieObj);
                            SET_GPR_U32(&mv.context, 29, 0u);
                            SET_GPR_U32(&mv.context, 31, 0u);
                            runtime->eeScheduler().queueInvocation(std::move(mv));
                        }
                    }
                    // TEST: [0x3BB2C0] is the "movie active" flag (reference = 1 at the movie; port = 0).
                    // 0x268570 skips the whole update chain when it is 0. It is set by 0x2674B0(1) from 0x250B50.
                    if (std::getenv("TOL_HOLD_ACTIVE") != nullptr)
                    {
                        runtime->Store32(rdram, ctx, 0x003BB2C0u, 1u);
                    }
                    if (std::getenv("TOL_HOLD_SLOT1") != nullptr && runtime->lookupFunction(0x00259780u) != nullptr)
                    {
                        // Call the movie update directly with a0=0, bypassing 0x259480's flag gate.
                        GuestInvocation s1{};
                        s1.kind = GuestInvocationKind::Interrupt;
                        s1.context = *ctx;
                        s1.context.pc = 0x00259780u;
                        SET_GPR_U32(&s1.context, 4, 0u);
                        SET_GPR_U32(&s1.context, 29, 0u);
                        SET_GPR_U32(&s1.context, 31, 0u);
                        runtime->eeScheduler().queueInvocation(std::move(s1));
                    }
                    // Slot 5 of the CRI dispatch table (0x49C6A0 + 5*0x30) is the server pump the reference
                    // runs per frame; it holds the movie/scene callbacks that lead to 0x267CA0. 0x1B7688 takes
                    // the slot index in a0.
                    if (runtime->lookupFunction(0x001B7688u) != nullptr)
                    {
                        GuestInvocation slot5{};
                        slot5.kind = GuestInvocationKind::Interrupt;
                        slot5.context = *ctx;
                        slot5.context.pc = 0x001B7688u;
                        SET_GPR_U32(&slot5.context, 4, 5u);
                        SET_GPR_U32(&slot5.context, 29, 0u);
                        SET_GPR_U32(&slot5.context, 31, 0u);
                        runtime->eeScheduler().queueInvocation(std::move(slot5));
                    }
                    ++sPumps;
                    if (std::getenv("TOL_TRACE_HOLD_PUMP") != nullptr &&
                        (sPumps <= 8u || (sPumps % 200u) == 0u))
                    {
                        std::fprintf(stderr, "[movie] HOLD-PUMP #%u (frame %u)\n", sPumps, sN);
                    }
                }
            }
        }
        if (std::getenv("TOL_TRACE_MOVIE") != nullptr && (sN <= 3u || (sN % 100u) == 0u))
        {
            const uint32_t gp = GPR_U32(ctx, 28);
            const uint32_t objAddr = gp + static_cast<uint32_t>(static_cast<int32_t>(-0x78D4));
            const uint32_t obj = runtime->Load32(rdram, ctx, objAddr);
            const uint32_t vt = (obj != 0u && obj + 0x40u <= PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, obj) : 0u;
            std::fprintf(stderr,
                         "[movie] FRAME #%u objAddr=0x%08X obj=0x%08X vtable=0x%08X status1F2=%u\n", sN, objAddr,
                         obj, vt,
                         runtime->Load8(rdram, ctx, 0x00407B92u)); // 0x4079A0 + 0x1F2 (this thread's status byte)
            if (vt != 0u && vt + 0x40u <= PS2_RAM_SIZE)
            {
                std::fprintf(stderr, "[movie] vtable 0x%08X:", vt);
                for (uint32_t i = 0u; i < 10u; ++i)
                {
                    std::fprintf(stderr, " +%X:0x%08X", i * 4u, runtime->Load32(rdram, ctx, vt + i * 4u));
                }
                std::fprintf(stderr, "\n");
            }
        }
        if (gMovieFramePrev != nullptr)
        {
            gMovieFramePrev(rdram, ctx, runtime);
        }
    }

    // The decode call at 0x267680 (`jal 0x12BED8`) is guarded by `if (*(0x3BB284) == 1) goto 0x2676F0` at
    // 0x267674, and 0x3BB284 is written only through FUN_00269BB0 (`sw a0,-0x4D7C(0x3C0000)`) and read through
    // FUN_00269BC0. Hooking the getter/setter pair names the value and the writer at the exact moment the movie
    // update decides whether to decode a frame.
    PS2Runtime::RecompiledFunction gFlagGetPrev = nullptr;
    PS2Runtime::RecompiledFunction gFlagSetPrev = nullptr;
    PS2Runtime::RecompiledFunction gDecodePrev = nullptr;

    void flagGetProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gFlagGetPrev != nullptr)
        {
            gFlagGetPrev(rdram, ctx, runtime);
        }
        static uint32_t sN = 0u;
        ++sN;
        if (sN <= 8u || (sN % 500u) == 0u)
        {
            std::fprintf(stderr, "[flag] GET #%u value=%u ra=0x%08X\n", sN, GPR_U32(ctx, 2), GPR_U32(ctx, 31));
        }
    }

    void flagSetProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sN = 0u;
        ++sN;
        if (sN <= 12u || (sN % 200u) == 0u)
        {
            std::fprintf(stderr, "[flag] SET #%u value=0x%08X ra=0x%08X a0=0x%08X\n", sN, GPR_U32(ctx, 4),
                         GPR_U32(ctx, 31), GPR_U32(ctx, 4));
        }
        if (gFlagSetPrev != nullptr)
        {
            gFlagSetPrev(rdram, ctx, runtime);
        }
    }

    void decodeProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sN = 0u;
        ++sN;
        if (sN <= 10u || (sN % 200u) == 0u)
        {
            std::fprintf(stderr, "[flag] DECODE 0x12BED8 #%u a0=0x%08X a1=0x%08X a2=0x%08X ra=0x%08X\n", sN,
                         GPR_U32(ctx, 4), GPR_U32(ctx, 5), GPR_U32(ctx, 6), GPR_U32(ctx, 31));
        }
        if (gDecodePrev != nullptr)
        {
            gDecodePrev(rdram, ctx, runtime);
        }
    }

    // 0x165420(obj) -> 0x1521C0(*(obj)): gates the loader transition in FUN_00204690. It is 1 only when the
    // EE thread whose +0x200 equals the handle has +0x1F0 == 1. Log the handle and the answer: the port takes
    // the 0x205EF0 wait-node path (which overwrites vtable 0x3D47D0 with 0x3D4790) when this returns 0.
    PS2Runtime::RecompiledFunction gWaitCheckPrev = nullptr;

    void waitCheckProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = GPR_U32(ctx, 4);
        const uint32_t id = (obj >= 0x00100000u && obj + 4u < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, obj) : 0u;
        uint32_t firstResult = 1u;
        uint32_t foundSlotNow = 0xFFFFFFFFu, foundStateNow = 0u;
        if (gWaitCheckPrev != nullptr)
        {
            gWaitCheckPrev(rdram, ctx, runtime);
            firstResult = GPR_U32(ctx, 2);
            // The guest's liveness poll reads an EE thread's +0x1F0 byte. In the port that byte can be
            // momentarily 0 at a context switch (measured: one sample of 40 returned 0 while the same TCB
            // was 1 on both sides of it). FUN_00204690 treats a single 0 as "never ready" and irreversibly
            // builds the wait node that overwrites vtable 0x3D47D0 with 0x3D4790, so the movie phase is
            // never created. Debounce: if this same handle was observed in state 1 within the last 250 ms,
            // a 0 is the transient, not an exit.
            // The guest's liveness poll reads an EE thread's +0x1F0 byte. In the port that byte can be
            // momentarily 0 at a context switch (measured: one sample of 40 returned 0 while the same TCB
            // was 1 before and after). FUN_00204690 treats a single 0 as "never ready" and irreversibly
            // builds the wait node that overwrites vtable 0x3D47D0 with 0x3D4790, so the movie phase is
            // never created. Debounce: remember when each handle was last seen in state 1; a later 0 within
            // that window is the transient, not an exit.
            for (uint32_t slot = 0u; slot < 8u; ++slot)
            {
                const uint32_t tcb = 0x00407160u + slot * 0x210u;
                if (runtime->Load32(rdram, ctx, tcb + 0x200u) == id)
                {
                    foundSlotNow = slot;
                    foundStateNow = static_cast<uint32_t>(runtime->Load8(rdram, ctx, tcb + 0x1F0u));
                    break;
                }
            }
            static const bool debounce = std::getenv("TOL_WAIT_DEBOUNCE") != nullptr;
            static std::map<uint32_t, std::chrono::steady_clock::time_point> sLastAlive;
            const auto now = std::chrono::steady_clock::now();
            if (foundStateNow == 1u)
            {
                sLastAlive[id] = now;
            }
            else if (debounce && firstResult == 0u && foundSlotNow != 0xFFFFFFFFu)
            {
                auto it = sLastAlive.find(id);
                if (it != sLastAlive.end() && now - it->second <= std::chrono::milliseconds(5000))
                {
                    SET_GPR_U32(ctx, 2, 1u); // report the sticky "thread exists" state
                    if (std::getenv("TOL_TRACE_WAIT") != nullptr)
                    {
                        std::fprintf(stderr, "[wait] DEBOUNCE id=0x%08X (state 0, seen 1 %lldus ago)\n", id,
                                     static_cast<long long>(
                                         std::chrono::duration_cast<std::chrono::microseconds>(now - it->second)
                                             .count()));
                    }
                }
            }
            // Robust liveness rule (default on, TOL_NO_WAIT_FIX disables): a thread that was started and
            // still has a valid resume PC is alive even when +0x1F0 is transiently 0 at a context switch.
            // A genuinely finished thread has +0x1AC cleared by the reaper. Without this the creator
            // treats one 0 as "never ready" and irreversibly builds the 0x2055B0 wait node, which is the
            // boot/movie stall (session 206.7).
            static const bool aliveFix = std::getenv("TOL_NO_WAIT_FIX") == nullptr;
            if (aliveFix && firstResult == 0u && foundSlotNow != 0xFFFFFFFFu)
            {
                const uint32_t tcb = 0x00407160u + foundSlotNow * 0x210u;
                const uint32_t alive1AC = runtime->Load32(rdram, ctx, tcb + 0x1ACu);
                const uint32_t resume1B4 = runtime->Load32(rdram, ctx, tcb + 0x1B4u);
                if (alive1AC == 1u && resume1B4 >= 0x00100000u && resume1B4 < PS2_RAM_SIZE)
                {
                    SET_GPR_U32(ctx, 2, 1u);
                    if (std::getenv("TOL_TRACE_WAIT") != nullptr)
                    {
                        std::fprintf(stderr,
                                     "[wait] ALIVE-FIX id=0x%08X slot=%u resume=0x%08X (state 0 ignored)\n", id,
                                     foundSlotNow, resume1B4);
                    }
                }
            }
        }
        static const bool env = std::getenv("TOL_TRACE_WAIT") != nullptr;
        if (env)
        {
            static uint32_t sN = 0u;
            ++sN;
            if (sN <= 40u)
            {
                uint32_t foundSlot = 0xFFFFFFFFu, foundState = 0u;
                for (uint32_t slot = 0u; slot < 8u; ++slot)
                {
                    const uint32_t tcb = 0x00407160u + slot * 0x210u;
                    if (runtime->Load32(rdram, ctx, tcb + 0x200u) == id)
                    {
                        foundSlot = slot;
                        foundState = static_cast<uint32_t>(runtime->Load8(rdram, ctx, tcb + 0x1F0u));
                        break;
                    }
                }
                uint32_t alive = 0u, resume = 0u;
                if (foundSlot != 0xFFFFFFFFu)
                {
                    const uint32_t tcb = 0x00407160u + foundSlot * 0x210u;
                    alive = runtime->Load32(rdram, ctx, tcb + 0x1ACu);
                    resume = runtime->Load32(rdram, ctx, tcb + 0x1B4u);
                }
                std::fprintf(stderr,
                             "[wait] #%u obj=0x%08X id=0x%08X first=%u now=%u (tcbSlot=%d st1F0=%u alive1AC=%u "
                             "resume1B4=0x%08X)\n",
                             sN, obj, id, firstResult, GPR_U32(ctx, 2),
                             foundSlot == 0xFFFFFFFFu ? -1 : static_cast<int>(foundSlot), foundState, alive, resume);
            }
        }
    }

    // 0x1652A0(obj): creates the loader/app-job green thread (0x151C80) and starts it (0x152030), storing the
    // handle at [obj]. The reference has that thread's guest TCB +0x1F0 == 1 immediately after creation, so
    // FUN_00204690's 0x165420 poll succeeds and it takes the 0x2073A0/0x206000 path (vtable 0x3D47D0). The
    // port leaves the byte 0 until the thread first runs, so the very next poll fails and the wait node
    // (0x205EF0 -> vtable 0x3D4790 -> 0x2055B0) is built instead, which is what blocks the movie phase.
    PS2Runtime::RecompiledFunction gStartPrev = nullptr;

    void startFix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool enabled = std::getenv("TOL_START_FIX") == nullptr;
        const uint32_t obj = GPR_U32(ctx, 4);
        if (gStartPrev != nullptr)
            gStartPrev(rdram, ctx, runtime);
        if (!enabled || obj < 0x00100000u || obj + 4u >= PS2_RAM_SIZE)
            return;
        const uint32_t handle = runtime->Load32(rdram, ctx, obj);
        if (std::getenv("TOL_TRACE_WAIT") != nullptr)
        {
            std::fprintf(stderr, "[wait] START obj=0x%08X handle=0x%08X\n", obj, handle);
        }
        if (handle < 0x00400000u || handle >= 0x00420000u)
            return;
        for (uint32_t slot = 0u; slot < 8u; ++slot)
        {
            const uint32_t tcb = 0x00407160u + slot * 0x210u;
            if (runtime->Load32(rdram, ctx, tcb + 0x200u) != handle)
                continue;
            if (std::getenv("TOL_TRACE_WAIT") != nullptr)
            {
                std::fprintf(stderr, "[wait] START match slot=%u st1F0=%u\n", slot,
                             static_cast<unsigned>(runtime->Load8(rdram, ctx, tcb + 0x1F0u)));
            }
            if (runtime->Load8(rdram, ctx, tcb + 0x1F0u) == 0u)
            {
                runtime->Store8(rdram, ctx, tcb + 0x1F0u, 1u);
                if (std::getenv("TOL_TRACE_WAIT") != nullptr)
                {
                    std::fprintf(stderr, "[wait] START-FIX obj=0x%08X handle=0x%08X slot=%u -> +1F0=1\n", obj,
                                 handle, slot);
                }
            }
            break;
        }
    }

    // 0x2052C0(obj) installs vtable 0x3D4790 (the fallback wait node, whose slot +0xC is the 0x2055B0 loop).
    // In the reference the movie-phase loader object (0x63D890) is built by 0x206000 with vtable 0x3D47D0 and
    // 0x2052C0 is never called on it. The port takes the fallback path once (a transient 0 from the liveness
    // poll) after 0x206000 has already installed the right vtable, and this constructor then clobbers it, so
    // 0x165400 dispatches 0x2055B0 forever instead of 0x206310. Preserve the movie vtable.
    PS2Runtime::RecompiledFunction gVtWritePrev = nullptr;
    uint32_t gVtPreserved = 0u;

    void vtWriteFix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool enabled = std::getenv("TOL_VT_FIX") == nullptr;
        const uint32_t obj = GPR_U32(ctx, 4);
        const uint32_t before =
            (enabled && obj >= 0x00100000u && obj + 0x14u < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, obj + 0x10u)
                                                                         : 0u;
        if (gVtWritePrev != nullptr)
            gVtWritePrev(rdram, ctx, runtime);
        if (!enabled || before != 0x003D47D0u)
            return;
        const uint32_t after = runtime->Load32(rdram, ctx, obj + 0x10u);
        if (after == 0x003D4790u)
        {
            runtime->Store32(rdram, ctx, obj + 0x10u, before);
            ++gVtPreserved;
            if (std::getenv("TOL_TRACE_WAIT") != nullptr)
            {
                std::fprintf(stderr, "[wait] VT-PRESERVE obj=0x%08X 0x3D4790 -> 0x3D47D0 (#%u)\n", obj,
                             gVtPreserved);
            }
        }
    }

    // Dispatcher guard. 0x165400 is `lw t9,0x10(a0); lw t9,0xC(t9); jr t9` - the scene node dispatcher.
    // Reference ground truth (PCSX2, boot 0..28 s): object 0x63D890 carries vtable 0x3D4750 during the three
    // logo cards, then 0x3D47D0 (slot +0xC = 0x206310) from t=19.68 s onward; it never becomes 0x3D4790 and
    // 0x2055B0 is never executed. In the port the movie loader is built with 0x3D47D0 by 0x206000, then some
    // path rewrites +0x10 to 0x3D4790 and the dispatcher enters the 0x2055B0 wait loop instead. Once the
    // movie-phase loader exists, keep the dispatcher on the reference's target.
    PS2Runtime::RecompiledFunction gLoaderBuildPrev = nullptr;
    PS2Runtime::RecompiledFunction gNodeDispatchPrev = nullptr;
    uint32_t gVtGuardCount = 0u;

    void loaderBuildProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = GPR_U32(ctx, 4);
        if (gLoaderBuildPrev != nullptr)
            gLoaderBuildPrev(rdram, ctx, runtime);
        if (obj == 0x0063D890u && runtime->Load32(rdram, ctx, obj + 0x10u) == 0x003D47D0u)
        {
            gMovieLoaderBuilt = true;
            if (std::getenv("TOL_TRACE_WAIT") != nullptr)
                std::fprintf(stderr, "[wait] MOVIE-LOADER-BUILT obj=0x%08X\n", obj);
        // (TOL_MOVIE_SHOW_FIX is invoked from movieUpdateGuard when the stage update actually starts, so
        // the manager and the 0x4aa4c0 script load are complete before the show callback runs.)
        }
    }

    // 0x206310 is the reference's movie-phase node update (vtable 0x3D47D0 slot +0xC). In the port some
    // path inside/after it rewrites the object's +0x10 to 0x3D4790, so the next dispatch enters 0x2055B0.
    // Restore the reference value once the update returns.
    void movieUpdateGuard(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_tolMovieUpdateTicks.fetch_add(1u, std::memory_order_relaxed);
        static const bool enabled = std::getenv("TOL_VT_FIX") == nullptr;
        const uint32_t obj = GPR_U32(ctx, 4);
        // Capture the movie-stage object's scene manager (+0x14, built by FUN_00206000) while the stage is
        // alive: it is what FUN_002062A0 (vtable +8, the "start the next unit / show screen" callback) passes
        // to FUN_003353C0, and the stage object itself is freed/reused at the film's end.
        if (obj == 0x0063D890u && runtime->Load32(rdram, ctx, obj + 0x10u) == 0x003D47D0u)
        {
            gMovieSceneManager.store(runtime->Load32(rdram, ctx, obj + 0x14u), std::memory_order_relaxed);
        }
        static const bool sShowFix = std::getenv("TOL_MOVIE_SHOW_FIX") != nullptr;
        if (sShowFix && obj == 0x0063D890u && !gMovieShowQueued.exchange(true))
        {
            const uint32_t mgr = runtime->Load32(rdram, ctx, obj + 0x14u);
            if (mgr >= 0x00100000u && mgr + 0x80u < PS2_RAM_SIZE)
            {
                const uint32_t old70 = runtime->Load32(rdram, ctx, mgr + 0x70u);
                std::fprintf(stderr,
                             "[wait] MOVIE-SHOW-FIX mgr=0x%08X +70=%08X +74=%08X +78=%08X +5C=%08X "
                             "sub4=0x%08X\n",
                             mgr, old70, runtime->Load32(rdram, ctx, mgr + 0x74u),
                             runtime->Load32(rdram, ctx, mgr + 0x78u),
                             runtime->Load32(rdram, ctx, mgr + 0x5Cu),
                             runtime->Load32(rdram, ctx, mgr + 4u));
                // FUN_00335360 copied the script descriptor {0, 5, 0} into +70/+74/+78; leave +74=5.
                if (old70 != 0u)
                {
                    runtime->Store32(rdram, ctx, mgr + 0x70u, 0u);
                    runtime->Store32(rdram, ctx, mgr + 0x74u, 0u);
                    runtime->Store32(rdram, ctx, mgr + 0x78u, 0u);
                }
                if (PS2Runtime::RecompiledFunction show = runtime->lookupFunction(0x002062A0u))
                {
                    R5900Context saved = *ctx;
                    SET_GPR_U32(ctx, 4, obj);
                    ctx->pc = 0x002062A0u;
                    show(rdram, ctx, runtime);
                    *ctx = saved;
                    gMovieShowRan.store(true, std::memory_order_relaxed);
                    std::fprintf(stderr, "[wait] MOVIE-SHOW-FIX called 0x2062A0(0x%08X)\n", obj);
                }
            }
            else
            {
                gMovieShowQueued.store(false, std::memory_order_relaxed);
            }
        }
        if (gNodeDispatchPrev != nullptr)
            gNodeDispatchPrev(rdram, ctx, runtime);
        if (enabled && gMovieLoaderBuilt && obj == 0x0063D890u &&
            runtime->Load32(rdram, ctx, obj + 0x10u) == 0x003D4790u)
        {
            runtime->Store32(rdram, ctx, obj + 0x10u, 0x003D47D0u);
            ++gVtGuardCount;
            if (std::getenv("TOL_TRACE_WAIT") != nullptr && (gVtGuardCount <= 8u || (gVtGuardCount % 100u) == 0u))
                std::fprintf(stderr, "[wait] VT-GUARD #%u obj=0x%08X -> 0x3D47D0\n", gVtGuardCount, obj);
        }
    }

    // Lifecycle trace for the loader TCB 0x4079A0 (+0x1F0 at 0x407B90). 0x151E90 is the green-thread
    // dispatcher/reaper; wrapping it and comparing the byte before/after names the dispatch that changes it
    // (the reaper clears it at 0x151F18 when it sees state 3). 0x152030 is "setup thread" (a0 = the handle).
    PS2Runtime::RecompiledFunction gTcb4DispatchPrev = nullptr;
    PS2Runtime::RecompiledFunction gTcb4SetupPrev = nullptr;

    void greenDispatchProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint8_t before = runtime->Load8(rdram, ctx, 0x00407B90u);
        const uint32_t a0 = GPR_U32(ctx, 4);
        if (gTcb4DispatchPrev != nullptr)
            gTcb4DispatchPrev(rdram, ctx, runtime);
        const uint8_t after = runtime->Load8(rdram, ctx, 0x00407B90u);
        if (before != after)
        {
            static uint32_t sN = 0u;
            if (++sN <= 40u)
            {
                std::fprintf(stderr,
                             "[wait] TCB4+1F0 %u->%u in 0x151E90 a0=0x%08X (resume1B4=0x%08X state1F0all: "
                             "0x%02X 0x%02X 0x%02X 0x%02X 0x%02X 0x%02X)\n",
                             before, after, a0, runtime->Load32(rdram, ctx, 0x00407B54u),
                             runtime->Load8(rdram, ctx, 0x00407160u + 0x1F0u),
                             runtime->Load8(rdram, ctx, 0x00407370u + 0x1F0u),
                             runtime->Load8(rdram, ctx, 0x00407580u + 0x1F0u),
                             runtime->Load8(rdram, ctx, 0x00407790u + 0x1F0u),
                             runtime->Load8(rdram, ctx, 0x004079A0u + 0x1F0u),
                             runtime->Load8(rdram, ctx, 0x00407BB0u + 0x1F0u));
            }
        }
    }

    void threadSetupProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sN = 0u;
        if (++sN <= 20u)
        {
            std::fprintf(stderr, "[wait] 0x152030 setup a0=0x%08X a1=0x%08X a2=0x%08X a3=0x%08X\n", GPR_U32(ctx, 4),
                         GPR_U32(ctx, 5), GPR_U32(ctx, 6), GPR_U32(ctx, 7));
        }
        if (gTcb4SetupPrev != nullptr)
            gTcb4SetupPrev(rdram, ctx, runtime);
    }

    // TOL_SKIP_MOVIE_HOLD test mode: replace the 0x2055B0 movie-hold node with a no-op that returns to its
    // caller. The movie is not played; the app frame continues so the title/menu and pad can be exercised.
    void movieSkipStub(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        SET_GPR_U32(ctx, 2, 1u);
        ctx->pc = GPR_U32(ctx, 31);
    }

    PS2Runtime::RecompiledFunction gHoldPumpEntryPrev = nullptr;
    uint32_t gHoldPumpEntries = 0u;

    void holdPumpEntryProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++gHoldPumpEntries;
        if (std::getenv("TOL_TRACE_HOLD_PUMP") != nullptr &&
            (gHoldPumpEntries <= 8u || (gHoldPumpEntries % 100u) == 0u))
        {
            std::fprintf(stderr, "[movie] 0x19A080 enter #%u ra=0x%08X sp=0x%08X pc=0x%08X\n", gHoldPumpEntries,
                         GPR_U32(ctx, 31), GPR_U32(ctx, 29), ctx->pc);
        }
        if (gHoldPumpEntryPrev != nullptr)
            gHoldPumpEntryPrev(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction gObj570Prev = nullptr;
    uint32_t gObj570Entries = 0u;
    uint32_t gMovieObj = 0u; // last a0 passed to 0x268570 (the real movie object, 0xB64A40 in the reference)

    void obj570Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = GPR_U32(ctx, 4);
        const bool ok = obj >= 0x00100000u && obj + 0x50u < PS2_RAM_SIZE;
        if (ok)
            gMovieObj = obj;
        ++gObj570Entries;
        if (gObj570Entries <= 12u || (gObj570Entries % 50u) == 0u)
        {
            std::fprintf(stderr,
                         "[obj570] #%u a0=0x%08X [+44]=0x%08X [+48]=0x%08X flag9B4=%u dev3BB060=0x%08X "
                         "dev+40=0x%08X\n",
                         gObj570Entries, obj, ok ? runtime->Load32(rdram, ctx, obj + 0x44u) : 0u,
                         ok ? runtime->Load32(rdram, ctx, obj + 0x48u) : 0u,
                         ok ? runtime->Load32(rdram, ctx, obj + 0x9B4u) : 0u,
                         runtime->Load32(rdram, ctx, 0x003BB060u),
                         runtime->Load32(rdram, ctx, 0x003BB060u + 0x40u));
        }
        // TOL_FIX_570: set the one-shot pending and the reference state (4) on the ACTUAL object.
        if (std::getenv("TOL_FIX_570") != nullptr && ok)
        {
            runtime->Store32(rdram, ctx, obj + 0x44u, 1u);
            runtime->Store32(rdram, ctx, obj + 0x48u, 4u);
            // 0x261C28 early-returns unless flag[5] at obj+0x9A0+5*4 is nonzero (reference = 1).
            runtime->Store32(rdram, ctx, obj + 0x9B4u, 1u);
        }
        if (gObj570Prev != nullptr)
            gObj570Prev(rdram, ctx, runtime);
        if (std::getenv("TOL_FIX_570") != nullptr && ok && runtime->lookupFunction(0x00264AE8u) != nullptr)
        {
            static uint32_t sCalls = 0u;
            if (++sCalls <= 8u || (sCalls % 100u) == 0u)
            {
                std::fprintf(stderr, "[obj570] -> 0x264AE8(a0=0x%08X) #%u\n", obj, sCalls);
            }
            GuestInvocation inv{};
            inv.kind = GuestInvocationKind::Interrupt;
            inv.context = *ctx;
            inv.context.pc = 0x00264AE8u;
            SET_GPR_U32(&inv.context, 4, obj);
            SET_GPR_U32(&inv.context, 29, 0u);
            SET_GPR_U32(&inv.context, 31, 0u);
            runtime->eeScheduler().queueInvocation(std::move(inv));
        }
    }

    PS2Runtime::RecompiledFunction gRingPrev = nullptr;
    uint32_t gRingCalls = 0u;

    void ringProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++gRingCalls;
        if (gRingCalls <= 2u)
        {
            const uint32_t ctxp = GPR_U32(ctx, 4);
            const uint32_t src = GPR_U32(ctx, 5);
            const uint32_t len = GPR_U32(ctx, 6);
            const uint32_t buf = (ctxp >= 0x00100000u && ctxp + 0x44u < PS2_RAM_SIZE)
                                     ? runtime->Load32(rdram, ctx, ctxp + 0x40u)
                                     : 0u;
            std::fprintf(stderr, "[ring] #%u ctx=0x%08X src=0x%08X len=0x%X buf=0x%08X\n", gRingCalls, ctxp, src,
                         len, buf);
            const auto hexdump = [&](const char *tag, uint32_t addr) {
                if (addr < 0x00100000u || addr + 32u >= PS2_RAM_SIZE)
                {
                    std::fprintf(stderr, "[ring] %s bad addr 0x%08X\n", tag, addr);
                    return;
                }
                std::fprintf(stderr, "[ring] %s 0x%08X:", tag, addr);
                for (uint32_t i = 0u; i < 32u; ++i)
                    std::fprintf(stderr, " %02X", runtime->Load8(rdram, ctx, addr + i));
                std::fprintf(stderr, "\n");
            };
            hexdump("src", src);
            hexdump("buf", buf);
            // Scan for the MPEG-2 sequence header start code 00 00 01 B3 around src and in the buffer.
            const auto scan = [&](const char *tag, uint32_t base, uint32_t window) {
                uint32_t found = 0u;
                for (uint32_t i = 0u; i + 4u < window; ++i)
                {
                    const uint32_t a = base + i;
                    if (a + 4u >= PS2_RAM_SIZE)
                        break;
                    if (runtime->Load8(rdram, ctx, a) == 0u && runtime->Load8(rdram, ctx, a + 1u) == 0u &&
                        runtime->Load8(rdram, ctx, a + 2u) == 1u && runtime->Load8(rdram, ctx, a + 3u) == 0xB3u)
                    {
                        found = a;
                        break;
                    }
                }
                std::fprintf(stderr, "[ring] %s scan 0x%08X..+0x%X -> 0x%08X\n", tag, base, window, found);
            };
            if (src >= 0x00100000u)
                scan("src-pos", src, 0x4000);
            if (buf >= 0x00100000u)
                scan("buf", buf, 0x20000);
            std::fprintf(stderr, "[ring] ctx+878=0x%08X buf+ec=0x%08X buf+f8=0x%08X\n",
                         (ctxp >= 0x00100000u) ? runtime->Load32(rdram, ctx, ctxp + 0x878u) : 0u,
                         (buf >= 0x00100000u) ? runtime->Load32(rdram, ctx, buf + 0xECu) : 0u,
                         (buf >= 0x00100000u) ? runtime->Load32(rdram, ctx, buf + 0xF8u) : 0u);
        }
        if (gRingPrev != nullptr)
            gRingPrev(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction gAd8Prev = nullptr;

    void ad8Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gAd8Prev != nullptr)
            gAd8Prev(rdram, ctx, runtime);
        // TEST (TOL_HOLD_CLEAR24): 0x259848 requires 0x259AD8() != [entry+4]; the reference has 0 here.
        SET_GPR_U32(ctx, 2, 0u);
    }

    PS2Runtime::RecompiledFunction gDevCheckPrev = nullptr;
    uint32_t gDevCheckEntries = 0u;

    void devCheckProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = GPR_U32(ctx, 4);
        const uint32_t mode = runtime->Load32(rdram, ctx, 0x003B9A0Cu);
        ++gDevCheckEntries;
        if (gDevCheckEntries <= 12u || (gDevCheckEntries % 50u) == 0u)
        {
            const bool ok = obj >= 0x00100000u && obj + 8u < PS2_RAM_SIZE;
            std::fprintf(stderr, "[dev] 0x259848 #%u obj=0x%08X mode=%u [+0]=0x%08X [+4]=0x%08X\n",
                         gDevCheckEntries, obj, mode, ok ? runtime->Load32(rdram, ctx, obj) : 0u,
                         ok ? runtime->Load32(rdram, ctx, obj + 4u) : 0u);
        }
        if (gDevCheckPrev != nullptr)
            gDevCheckPrev(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction gPumpSlotPrev = nullptr;
    uint32_t gPumpSlotEntries = 0u;

    void pumpSlotProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++gPumpSlotEntries;
        if (gPumpSlotEntries <= 8u || (gPumpSlotEntries % 100u) == 0u)
        {
            std::fprintf(stderr, "[movie] 0x1B7688 enter #%u a0=%u ra=0x%08X sp=0x%08X\n", gPumpSlotEntries,
                         GPR_U32(ctx, 4), GPR_U32(ctx, 31), GPR_U32(ctx, 29));
        }
        if (gPumpSlotPrev != nullptr)
            gPumpSlotPrev(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction gMovieStageDonePrev = nullptr;

    void movieStageDoneProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gMovieStageDonePrev != nullptr)
            gMovieStageDonePrev(rdram, ctx, runtime);
        if (std::getenv("TOL_TRACE_MOVIE_DONE") != nullptr)
        {
            static uint32_t sN = 0u;
            ++sN;
            if (sN <= 24u || (sN % 200u) == 0u)
            {
                const uint32_t a0 = GPR_U32(ctx, 4);
                const uint32_t mgr = (a0 >= 0x00100000u && a0 + 0x18u < PS2_RAM_SIZE)
                                         ? runtime->Load32(rdram, ctx, a0 + 0x14u)
                                         : 0u;
                std::fprintf(stderr,
                             "[moviedone] #%u a0=0x%08X v0=%u mgr=0x%08X sub4=0x%08X +70=%u +74=%u +78=%u +5C=%u\n",
                             sN, a0, GPR_U32(ctx, 2), mgr,
                             (mgr >= 0x100000u && mgr + 8u < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, mgr + 4u)
                                                                             : 0u,
                             (mgr >= 0x100000u && mgr + 0x80u < PS2_RAM_SIZE)
                                 ? runtime->Load32(rdram, ctx, mgr + 0x70u)
                                 : 0u,
                             (mgr >= 0x100000u && mgr + 0x80u < PS2_RAM_SIZE)
                                 ? runtime->Load32(rdram, ctx, mgr + 0x74u)
                                 : 0u,
                             (mgr >= 0x100000u && mgr + 0x80u < PS2_RAM_SIZE)
                                 ? runtime->Load32(rdram, ctx, mgr + 0x78u)
                                 : 0u,
                             (mgr >= 0x100000u && mgr + 0x80u < PS2_RAM_SIZE)
                                 ? runtime->Load32(rdram, ctx, mgr + 0x5Cu)
                                 : 0u);
            }
        }
        static const bool keep = std::getenv("TOL_MOVIE_STAGE_KEEP") != nullptr;
        if (keep)
        {
            static uint32_t sN = 0u;
            if (sN++ < 8u)
                std::fprintf(stderr, "[moviestage] keep: done=%u -> 0\n", GPR_U32(ctx, 2));
            SET_GPR_U32(ctx, 2, 0u);
        }
        // TOL_MOVIE_SYNC_HOST=1 (experiment): make the guest movie stage live exactly as long as the
        // host-presented film. While the host movie is active the stage's done test returns 0 (the
        // 0x206310 loop keeps running); at the real host EOF it returns 1 so the stage exits and the
        // loader proceeds to the next stage in order (logos -> movie -> title).
        static const bool sSyncHost = std::getenv("TOL_MOVIE_SYNC_HOST") != nullptr;
        if (sSyncHost)
        {
            static bool sLoggedEnd = false;
            const bool end = gHostMovieCleared.load(std::memory_order_relaxed);
            if (!end)
            {
                if (GPR_U32(ctx, 2) != 0u)
                    SET_GPR_U32(ctx, 2, 0u);
            }
            else
            {
                SET_GPR_U32(ctx, 2, 1u);
                if (!sLoggedEnd)
                {
                    sLoggedEnd = true;
                    std::fprintf(stderr, "[moviestage] sync-host: host film ended -> stage done=1\n");
                }
            }
        }
    }



    void installMovieProbe(PS2Runtime &runtime)
    {
        // TOL_MOVIE_STAGE_KEEP=1: FUN_00206210 is the movie-stage node's "is the stage finished" test; it goes
        // true (state 4) when the opening movie ends, and the loader then leaves the stage. In the reference the
        // title screen is still driven from inside this stage (the title background is IPU video), so keeping the
        // stage alive after the film is how the title loop is reached without leaving the node.
        if (runtime.lookupFunction(0x00206210u) != nullptr)
        {
            gMovieStageDonePrev = runtime.lookupFunction(0x00206210u);
            runtime.replaceFunction(0x00206210u, &movieStageDoneProbe);
        }

        if (std::getenv("TOL_TRACE_HOLD_PUMP") != nullptr)
        {
            if (PS2Runtime::RecompiledFunction p = runtime.lookupFunction(0x001B7688u))
            {
                gPumpSlotPrev = p;
                runtime.replaceFunction(0x001B7688u, &pumpSlotProbe);
            }
            if (PS2Runtime::RecompiledFunction d = runtime.lookupFunction(0x00259848u))
            {
                gDevCheckPrev = d;
                runtime.replaceFunction(0x00259848u, &devCheckProbe);
            }
            if (std::getenv("TOL_HOLD_CLEAR24") != nullptr)
            {
                if (PS2Runtime::RecompiledFunction a = runtime.lookupFunction(0x00259AD8u))
                {
                    gAd8Prev = a;
                    runtime.replaceFunction(0x00259AD8u, &ad8Probe);
                }
            }
            if (PS2Runtime::RecompiledFunction o = runtime.lookupFunction(0x00268570u))
            {
                gObj570Prev = o;
                runtime.replaceFunction(0x00268570u, &obj570Probe);
            }
            if (std::getenv("TOL_TRACE_RING") != nullptr)
            {
                if (PS2Runtime::RecompiledFunction r = runtime.lookupFunction(0x0012CB78u))
                {
                    gRingPrev = r;
                    runtime.replaceFunction(0x0012CB78u, &ringProbe);
                }
            }
        }
        if (std::getenv("TOL_TRACE_HOLD_PUMP") != nullptr)
        {
            if (PS2Runtime::RecompiledFunction p = runtime.lookupFunction(0x0019A080u))
            {
                gHoldPumpEntryPrev = p;
                runtime.replaceFunction(0x0019A080u, &holdPumpEntryProbe);
            }
        }
        if (std::getenv("TOL_TRACE_WAIT") != nullptr)
        {
            if (PS2Runtime::RecompiledFunction d = runtime.lookupFunction(0x00151E90u))
            {
                gTcb4DispatchPrev = d;
                runtime.replaceFunction(0x00151E90u, &greenDispatchProbe);
            }
            if (PS2Runtime::RecompiledFunction s = runtime.lookupFunction(0x00152030u))
            {
                gTcb4SetupPrev = s;
                runtime.replaceFunction(0x00152030u, &threadSetupProbe);
            }
        }
        if (std::getenv("TOL_VT_FIX") == nullptr)
        {
            if (PS2Runtime::RecompiledFunction v = runtime.lookupFunction(0x002052C0u))
            {
                gVtWritePrev = v;
                runtime.replaceFunction(0x002052C0u, &vtWriteFix);
            }
            if (PS2Runtime::RecompiledFunction b = runtime.lookupFunction(0x00206000u))
            {
                gLoaderBuildPrev = b;
                runtime.replaceFunction(0x00206000u, &loaderBuildProbe);
            }
            if (PS2Runtime::RecompiledFunction d = runtime.lookupFunction(0x00206310u))
            {
                gNodeDispatchPrev = d;
                runtime.replaceFunction(0x00206310u, &movieUpdateGuard);
            }
        }
        if (std::getenv("TOL_START_FIX") == nullptr)
        {
            if (PS2Runtime::RecompiledFunction s = runtime.lookupFunction(0x001652A0u))
            {
                gStartPrev = s;
                runtime.replaceFunction(0x001652A0u, &startFix);
            }
        }
        if (std::getenv("TOL_TRACE_WAIT") != nullptr || std::getenv("TOL_NO_WAIT_FIX") == nullptr)
        {
            if (PS2Runtime::RecompiledFunction w = runtime.lookupFunction(0x00165420u))
            {
                gWaitCheckPrev = w;
                runtime.replaceFunction(0x00165420u, &waitCheckProbe);
            }
        }
        PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x002055B0u);
        if (fn != nullptr && std::getenv("TOL_TRACE_MOVIE") != nullptr)
        {
            gMovieLoopPrev = fn;
            runtime.replaceFunction(0x002055B0u, &movieLoopProbe);
            std::fprintf(stderr, "[movie] probe installed on 0x002055B0\n");
        }
        // FUN_00204ED0 is called once per loop iteration (`jal 0x204ED0` at 0x20579C), so it is the sampler
        // that can see the object AFTER the function has initialised it - at ENTER it is still the previous
        // frame's value (measured null on the first call).
        PS2Runtime::RecompiledFunction frame = runtime.lookupFunction(0x00204ED0u);
        if (frame != nullptr && (std::getenv("TOL_NO_HOLD_PUMP") == nullptr ||
                                 std::getenv("TOL_TRACE_MOVIE") != nullptr ||
                                 std::getenv("TOL_SKIP_MOVIE_HOLD") != nullptr))
        {
            gMovieFramePrev = frame;
            runtime.replaceFunction(0x00204ED0u, &movieFrameProbe);
        }
        if (std::getenv("TOL_MOVIE_FLAGS") != nullptr)
        {
            if (PS2Runtime::RecompiledFunction f = runtime.lookupFunction(0x00262870u))
            {
                gMovieFrameUpdatePrev = f;
                runtime.replaceFunction(0x00262870u, &movieFrameUpdateProbe);
                std::fprintf(stderr, "[mflags] probe installed on 0x00262870\n");
            }
        }
        if (std::getenv("TOL_SLOT5") != nullptr)
        {
            if (PS2Runtime::RecompiledFunction s = runtime.lookupFunction(0x0026B520u))
            {
                gSlotSetPrev = s;
                runtime.replaceFunction(0x0026B520u, &slotSetProbe);
            }
            if (PS2Runtime::RecompiledFunction g = runtime.lookupFunction(0x0026B6E8u))
            {
                gSlotGetPrev = g;
                runtime.replaceFunction(0x0026B6E8u, &slotGetProbe);
            }
            std::fprintf(stderr, "[slot5] probes installed (set=%s get=%s)\n",
                         gSlotSetPrev != nullptr ? "ok" : "NULL", gSlotGetPrev != nullptr ? "ok" : "NULL");
        }
        if (std::getenv("TOL_TRACE_MOVIE") != nullptr)
        {
            if (PS2Runtime::RecompiledFunction g = runtime.lookupFunction(0x00269BC0u))
            {
                gFlagGetPrev = g;
                runtime.replaceFunction(0x00269BC0u, &flagGetProbe);
            }
            if (PS2Runtime::RecompiledFunction s = runtime.lookupFunction(0x00269BB0u))
            {
                gFlagSetPrev = s;
                runtime.replaceFunction(0x00269BB0u, &flagSetProbe);
            }
            if (PS2Runtime::RecompiledFunction d = runtime.lookupFunction(0x0012BED8u))
            {
                gDecodePrev = d;
                runtime.replaceFunction(0x0012BED8u, &decodeProbe);
            }
            std::fprintf(stderr, "[flag] probes installed (get=%s set=%s decode=%s)\n",
                         gFlagGetPrev != nullptr ? "ok" : "NULL", gFlagSetPrev != nullptr ? "ok" : "NULL",
                         gDecodePrev != nullptr ? "ok" : "NULL");
        }
        if (std::getenv("TOL_SKIP_MOVIE_HOLD") != nullptr)
        {
            // Installed last so it wins over the trace wrapper. Test-only: the movie is skipped.
            runtime.replaceFunction(0x002055B0u, &movieSkipStub);
            std::fprintf(stderr, "[movie] SKIP-HOLD: 0x2055B0 replaced with return stub (movie skipped)\n");
        }
    }

    void installRetChainProbes(PS2Runtime &runtime)
    {        PS2Runtime::RecompiledFunction entry = runtime.lookupFunction(0x001B43E0u);
        if (entry != nullptr)
        {
            gRetChainEntryPrev = entry;
            runtime.replaceFunction(0x001B43E0u, &retChainEntryProbe);
        }
        PS2Runtime::RecompiledFunction epilogue = runtime.lookupFunction(0x001B4458u);
        if (epilogue != nullptr)
        {
            gRetChainEpiloguePrev = epilogue;
            runtime.replaceFunction(0x001B4458u, &retChainEpilogueProbe);
        }
        // The row's prologue is reached through the thunk 0x19A9C0, which calls the corpus function directly
        // (bypassing replaceFunction), so log the thunk instead: whatever $ra it is entered with is what the
        // prologue stores into the frame slot.
        PS2Runtime::RecompiledFunction thunk = runtime.lookupFunction(0x0019A9C0u);
        if (thunk != nullptr)
        {
            gRetChainThunkPrev = thunk;
            runtime.replaceFunction(0x0019A9C0u, &retChainThunkProbe);
        }
        std::fprintf(stderr, "[retchain] INSTALL entry=%s epilogue=%s thunk=%s\n",
                     entry != nullptr ? "ok" : "NULL", epilogue != nullptr ? "ok" : "NULL",
                     thunk != nullptr ? "ok" : "NULL");
    }

    PS2Runtime::RecompiledFunction gAdxDetachPrev = nullptr;
    PS2Runtime::RecompiledFunction gStreamStopPrev = nullptr;
    PS2Runtime::RecompiledFunction gStreamStopWrapPrev = nullptr;

    // Thread identity: the "stop all streams" chain is FUN_0019A2B0 -> FUN_00199988 -> ... -> FUN_00199E30
    // (the detach handshake). FUN_0019A2B0 has *no* direct xref, so it is reached through a function pointer.
    // Logging currentThreadId(), $ra (the call site) and $sp at both entries names the thread that executes the
    // stop and the indirect site that started it - which is what must move off the worker's thread.
    void streamStopProbeImpl(const char *tag, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                             PS2Runtime::RecompiledFunction prev)
    {
        const uint32_t ra = GPR_U32(ctx, 31);
        const uint32_t sp = GPR_U32(ctx, 29);
        const int cur = static_cast<int>(runtime->eeScheduler().currentThreadId());
        if (prev != nullptr)
        {
            prev(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && (sCalls <= 12u || (sCalls % 500u) == 0u))
        {
            std::fprintf(stderr, "[stop] %s #%u curThread=%d ra=0x%08X sp=0x%08X\n", tag, sCalls, cur, ra, sp);
        }
    }

    void streamStopProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        streamStopProbeImpl("19988", rdram, ctx, runtime, gStreamStopPrev);
    }

    void streamStopWrapProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        streamStopProbeImpl("19a2b0", rdram, ctx, runtime, gStreamStopWrapPrev);
    }

    void installStreamStopProbes(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x00199988u) != nullptr)
        {
            gStreamStopPrev = runtime.lookupFunction(0x00199988u);
            runtime.replaceFunction(0x00199988u, &streamStopProbe);
        }
        if (runtime.lookupFunction(0x0019A2B0u) != nullptr)
        {
            gStreamStopWrapPrev = runtime.lookupFunction(0x0019A2B0u);
            runtime.replaceFunction(0x0019A2B0u, &streamStopWrapProbe);
        }
    }

    // FUN_00199E30 is the ADX stream detach handshake:
    //     while (*(0x394380) == 0) { *(0x394378) = 1; ChangeThreadPriority(t,1); WakeupThread(t); step(t); }
    // and the worker it wakes (thread entry 0x198C60) answers by setting *(0x394380) = 1 and exiting.
    // If the thread it wakes is the thread currently executing this loop, the handshake can never complete -
    // that would explain both the 4096-spin detach hack in the port and the loader stalling here.
    void adxDetachProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && (sCalls <= 4u || (sCalls % 2000u) == 0u))
        {
            const uint32_t tid = runtime->Load32(rdram, ctx, 0x00394358u);
            const uint32_t flagWait = runtime->Load32(rdram, ctx, 0x00394378u);
            const uint32_t flagDone = runtime->Load32(rdram, ctx, 0x00394380u);
            // TCB layout: base 0x407160, stride 0x210, entry at +0x1B0, resume pc at +0x1B4.
            const uint32_t tcb = (tid < 64u) ? (0x00407160u + tid * 0x210u) : 0u;
            const bool tcbOk = (tcb >= 0x00407160u && tcb + 0x210u <= 0x00407E00u);
            // Why does this run on the worker's thread? $ra names the caller (a guest return address means a
            // normal call; ra == 0 means an invocation/thread entry) and currentThreadId() names the carrier.
            std::fprintf(stderr,
                         "[adxdet] #%u tid=0x%08X curThread=%d ra=0x%08X sp=0x%08X wait=%u done=%u "
                         "tcbEntry=0x%08X tcbPc=0x%08X\n",
                         sCalls, tid, static_cast<int>(runtime->eeScheduler().currentThreadId()), GPR_U32(ctx, 31),
                         GPR_U32(ctx, 29), flagWait, flagDone,
                         tcbOk ? runtime->Load32(rdram, ctx, tcb + 0x1B0u) : 0u,
                         tcbOk ? runtime->Load32(rdram, ctx, tcb + 0x1B4u) : 0u);
            // Who *is* the ADX worker (entry 0x198C60) in this port? Scan the thread table once and name every
            // live slot, so "tid 2" can be checked against the thread the guest actually created.
            if (sCalls == 1u)
            {
                for (uint32_t i = 0u; i < 16u; ++i)
                {
                    const uint32_t t = 0x00407160u + i * 0x210u;
                    const uint32_t entry = runtime->Load32(rdram, ctx, t + 0x1B0u);
                    const uint32_t pc = runtime->Load32(rdram, ctx, t + 0x1B4u);
                    const uint8_t alive = static_cast<uint8_t>(runtime->Load8(rdram, ctx, t + 0x1ACu));
                    const uint8_t state = static_cast<uint8_t>(runtime->Load8(rdram, ctx, t + 0x1F0u));
                    if (entry != 0u || pc != 0u || alive != 0u || state != 0u)
                    {
                        std::fprintf(stderr, "[adxdet]   slot=%u entry=0x%08X pc=0x%08X alive=%u state=%u%s\n", i,
                                     entry, pc, static_cast<unsigned>(alive), static_cast<unsigned>(state),
                                     (entry == 0x00198C60u) ? "   <-- ADX worker entry" : "");
                    }
                }
            }
        }
        if (gAdxDetachPrev != nullptr)
        {
            gAdxDetachPrev(rdram, ctx, runtime);
        }
    }

    void installAdxDetachProbe(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x00199E30u) != nullptr)
        {
            gAdxDetachPrev = runtime.lookupFunction(0x00199E30u);
            runtime.replaceFunction(0x00199E30u, &adxDetachProbe);
        }
    }

    // The task tree's leaf (vtable 0x3D7140, step 0x301B00). Its step ends with
    //     node->vtable[0x18](node, param_2, 1)          -> 0x20D370: node+4 = param_2; node+8 = 1
    // so the a1 handed to it *is* the successor it publishes. PCSX2 at 0x2E0A3C shows a live leaf
    // (0x63E740) with +4 = 0x63DA00 and busy = 1; the port's leaf has +4 = 0 and busy = 0, which pins the
    // difference to this argument: either the step is never called, or it is called with a1 = 0.
    void leafStepProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t node = GPR_U32(ctx, 4);
        const uint32_t arg = GPR_U32(ctx, 5);
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && (sCalls <= 10u || (sCalls % 200u) == 0u))
        {
            const bool ok = (node >= 0x00100000u && node + 0x60u < PS2_RAM_SIZE);
            std::fprintf(stderr, "[leafstep] #%u node=0x%08X a1=0x%08X state(+38)=%d busy(+8)=%u +4=0x%08X\n",
                         sCalls, node, arg, ok ? static_cast<int>(runtime->Load32(rdram, ctx, node + 0x38u)) : -1,
                         ok ? static_cast<unsigned>(runtime->Load8(rdram, ctx, node + 8u)) : 0u,
                         ok ? runtime->Load32(rdram, ctx, node + 4u) : 0u);
        }
        if (gLeafStepPrev != nullptr)
        {
            gLeafStepPrev(rdram, ctx, runtime);
        }
    }

    // FUN_00320D50 is the loader *orchestrator's* step: `switch (*(u16*)(obj+0x7C))` with cases 1..0xB, where
    // case 3 is FUN_003211C0 - the reserver, the only code that reserves/reads/submits a job entry. The app
    // object (0x63E3D0) sits in outer state 1 / phase 3 waiting for `+4` (a child) to become nonzero, and
    // phase 3's very first test is `if (!*(int*)(param_1+4)) return 0;`. So the orchestrator's +0x7C state is
    // the next gate: if it never reaches 3, nothing ever attaches the child the app is waiting for.
    void orderOrchProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = GPR_U32(ctx, 4);
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && (sCalls <= 6u || (sCalls % 200u) == 0u))
        {
            const bool ok = (obj >= 0x00100000u && obj + 0x90u < PS2_RAM_SIZE);
            std::fprintf(stderr, "[orch] #%u obj=0x%08X state(+7C)=%u next(+7E)=0x%04X f80=0x%08X childRet=0x%08X\n",
                         sCalls, obj,
                         ok ? static_cast<unsigned>(runtime->Load16(rdram, ctx, obj + 0x7Cu)) : 0xFFFFu,
                         ok ? static_cast<unsigned>(runtime->Load16(rdram, ctx, obj + 0x7Eu)) : 0xFFFFu,
                         ok ? runtime->Load32(rdram, ctx, obj + 0x80u) : 0u, gChildRetObj);
        }
        if (gOrdOrchPrev != nullptr)
        {
            gOrdOrchPrev(rdram, ctx, runtime);
        }
    }

    void orderSubmProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        orderEvent("subm", ctx);   // ra tells whether FUN_003211C0 (ra=0x3215C0) or the pump (ra=0x151F88) drives it        if (gOrdSubmPrev != nullptr)
        {
            gOrdSubmPrev(rdram, ctx, runtime);
        }
    }

    void orderEnt0Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        orderEvent("ent0", ctx);   // 0x1C8660 - the last call in FUN_003211C0
        if (gOrdEnt0Prev != nullptr)
        {
            gOrdEnt0Prev(rdram, ctx, runtime);
        }
    }

    void orderClm2Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        orderEvent("clm2", ctx);   // 0x2E1F80 entry: ra distinguishes 0x32133C (reserver) from 0x365840 (phase)
        if (gOrdClm2Prev != nullptr)
        {
            gOrdClm2Prev(rdram, ctx, runtime);
        }
    }

    PS2Runtime::RecompiledFunction gOrdPmPrev = nullptr;

    // Entry-PC probe for FUN_00365700 (the phase machine).
    //
    // The emitted dispatch table makes interior pcs legal entry points, and the resume-at-delay-slot path is
    // special-cased:
    //     label_365830: if (ctx->pc == 0x365830) { <delay slot>; ctx->pc = 0x365834; goto label_365834; }
    // i.e. entering with pc == 0x365830 jumps straight into the CLAIM path without ever evaluating
    // `bnel $v0,$zero,0x365B9C`. Since the child step provably returned nonzero once and the claim still ran,
    // this probe checks whether the function is being re-entered at an interior pc.
    void orderPmProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        if (sEnv)
        {
            ++sCalls;
            if (sCalls <= 24u || (sCalls % 200u) == 0u)
            {
                std::fprintf(stderr, "[pm] #%u entrypc=0x%08X ra=0x%08X\n", sCalls,
                             static_cast<unsigned>(ctx->pc), GPR_U32(ctx, 31));
            }
        }
        if (gOrdPmPrev != nullptr)
        {
            gOrdPmPrev(rdram, ctx, runtime);
        }
    }

    PS2Runtime::RecompiledFunction gOrdRelAPrev = nullptr;
    PS2Runtime::RecompiledFunction gOrdRelBPrev = nullptr;

    // The two release-chain heads. 0x2E15C0 is the body whose tail (0x2E1D30) clears bit 1 with `status & ~2`;
    // 0x2E0A70 is its only other caller. Both were expected to be dead in the port - these probes make that a
    // measurement instead of an inference from the call graph.
    void orderRelAProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        orderEvent("relA", ctx);
        if (gOrdRelAPrev != nullptr)
        {
            gOrdRelAPrev(rdram, ctx, runtime);
        }
    }

    void orderRelBProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        orderEvent("relB", ctx);
        if (gOrdRelBPrev != nullptr)
        {
            gOrdRelBPrev(rdram, ctx, runtime);
        }
    }

    PS2Runtime::RecompiledFunction gOrdSub2Prev = nullptr;

    // Why the release at 0x2E0A58 never runs.
    //
    // The submit row does its own release, immediately after filling entry+6:
    //   0x2E0A30 sb v1,0(s0)        status
    //   0x2E0A34 jal func_2DF590
    //   0x2E0A38   delay: sh v0,0(s1)   entry+6
    //   0x2E0A4C addiu v1,zero,-3
    //   0x2E0A50 and v1,a1,v1       status & ~2   <- clears bit 1
    //   0x2E0A58 sb v1,0(s0)        <- THE RELEASE
    // The write watch saw 0x2E0A30 and 0x2E0A38 but never 0x2E0A58, and everything between is straight-line.
    // So the only way it is skipped is that func_2DF590 does not return. This probe prints on entry and
    // (separately) after the call, so a missing "ret" line proves it.
    void orderSub2Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t a0 = GPR_U32(ctx, 4);
        orderEvent("sub2", ctx);
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        if (sEnv)
        {
            ++sCalls;
            if (sCalls <= 10u)
            {
                std::fprintf(stderr, "[sub2] #%u enter a0=0x%08X ra=0x%08X sp=0x%08X\n", sCalls, a0, GPR_U32(ctx, 31),
                         GPR_U32(ctx, 29));
            }
        }
        if (gOrdSub2Prev != nullptr)
        {
            gOrdSub2Prev(rdram, ctx, runtime);
        }
        // EXPERIMENT (TOL_TRY_RESUME): the TCB dump puts the resume PC at TCB+0x1B4 - working slot 4 holds its
        // parked PC (0x3661DC) while slot 5 still holds its ENTRY (0x2E09E0) - and +0x1AC is 1 on every working
        // thread but 0 on slot 5. Write the continuation and the flag, then look for the release write at
        // 0x2E0A58: that is the acceptance test for the whole diagnosis.
        static const bool sTryResume = std::getenv("TOL_TRY_RESUME") != nullptr;
        if (sTryResume && sCalls == 1u)
        {
            runtime->Store32(rdram, ctx, 0x00407BB0u + 0x1B4u, 0x002E0A3Cu);
            runtime->Store32(rdram, ctx, 0x00407BB0u + 0x1ACu, 1u);
            // The runnable flag: working threads carry 0x01000401 at TCB+0x1F0, slot 5 has 0x01000101
            // (differing bit 0x400). Also relink it: working threads have a non-null +0x1FC.
            runtime->Store32(rdram, ctx, 0x00407BB0u + 0x1F0u, 0x01000401u);
            runtime->Store32(rdram, ctx, 0x00407BB0u + 0x1FCu, 0x004079A0u);
            std::fprintf(stderr, "[try] slot5: +0x1B4:=0x002E0A3C +0x1AC:=1 +0x1F0:=0x01000401 +0x1FC:=0x004079A0\n");
        }
        if (sEnv && sCalls <= 10u)
        {
            std::fprintf(stderr, "[sub2] #%u ret  v0=0x%08X nextpc=0x%08X slot[0x417510]=0x%08X\n", sCalls,
                         GPR_U32(ctx, 2), static_cast<unsigned>(ctx->pc),
                         runtime->Load32(rdram, ctx, 0x00417510u));
            // Was the suspended continuation recorded anywhere? If neither 0x2E0A3C (the guest's expected resume
            // point) nor 0x2DF5DC (the return address inside the switching call) exists in any context/stack area
            // after the switch, then the context save never captured this thread's continuation at all.
            static const uint32_t kNeedles[2] = {0x002E0A3Cu, 0x002DF5DCu};
            static const uint32_t kRanges[3][2] = {{0x00407000u, 0x00408000u},   // TCB blocks
                                                  {0x0048F000u, 0x00490000u},   // context save area (0x48F590)
                                                  {0x00417000u, 0x00418000u}};  // the submit thread's stack
            for (int n = 0; n < 2; ++n)
            {
                uint32_t hits = 0u;
                uint32_t firstAt = 0u;
                for (int r = 0; r < 3; ++r)
                {
                    for (uint32_t a = kRanges[r][0]; a + 4u <= kRanges[r][1]; a += 4u)
                    {
                        if (runtime->Load32(rdram, ctx, a) == kNeedles[n])
                        {
                            if (hits == 0u)
                            {
                                firstAt = a;
                            }
                            ++hits;
                        }
                    }
                }
                std::fprintf(stderr, "[sub2]   needle 0x%08X recorded %u time(s), first at 0x%08X%s\n", kNeedles[n], hits,
                             firstAt,
                             (firstAt >= 0x0048F000u && firstAt < 0x00490000u)   ? "  <- CONTEXT TABLE"
                             : (firstAt >= 0x00407000u && firstAt < 0x00408000u) ? "  <- TCB BLOCK"
                                                                                : "  <- STACK FRAME");
            }
            // Layout of the context save area, read from our own memory (PCSX2's copy of this address read
            // inconsistently, so it cannot be trusted for structure).
            const uint32_t ctxBase = 0x0048F590u;
            for (uint32_t off = 0u; off < 0x400u; off += 16u)
            {
                std::fprintf(stderr, "[ctx] %08X:", ctxBase + off);
                for (uint32_t i = 0u; i < 16u; i += 4u)
                {
                    std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, ctxBase + off + i));
                }
                std::fprintf(stderr, "\n");
            }
            // Locate the submit thread's block by its stack pointer (~0x417xxx, restored at block+0xE0).
            for (uint32_t off = 0u; off < 0x400u; off += 4u)
            {
                const uint32_t v = runtime->Load32(rdram, ctx, ctxBase + off);
                if ((v & 0xFFFFF000u) == 0x00417000u)
                {
                    std::fprintf(stderr, "[ctx] sp-like 0x%08X at block+0x%03X\n", v, off);
                }
            }

            // The context table points at the TCBs (0x48F7C0 -> 0x00407BB0 = slot 5), so the register save area
            // lives inside the TCB. Find which offset holds a thread's resume PC by scanning the working threads
            // (slot 4's parked PC 0x3661DC is dispatched 11x) against the dead one (slot 5).
            static const uint32_t kPcs[5] = {0x003661DCu, 0x002E0A3Cu, 0x00233FC0u, 0x002DF5DCu, 0x002E09E0u};
            static const char *kPcName[5] = {"slot4-parked-pc", "expected-resume-pc", "switch-target-pc",
                                             "inner-return-ra", "submit-entry-pc"};
            for (uint32_t slot = 2u; slot <= 5u; ++slot)
            {
                const uint32_t tcb = 0x00407160u + slot * 0x210u;
                for (int n = 0; n < 5; ++n)
                {
                    for (uint32_t off = 0u; off + 4u <= 0x1D0u; off += 4u)
                    {
                        if (runtime->Load32(rdram, ctx, tcb + off) == kPcs[n])
                        {
                            std::fprintf(stderr, "[tcb] slot%u tcb=0x%08X +0x%03X = %-18s 0x%08X\n", slot, tcb, off,
                                         kPcName[n], kPcs[n]);
                        }
                    }
                }
                // The ra/pc neighbourhood plus the saved sp, for a direct side-by-side.
                std::fprintf(stderr, "[tcb] slot%u tcb=0x%08X sp@+0xE0=0x%08X ra@+0x1A8=0x%08X +0x1AC=0x%08X state@+0x1F0=%u\n",
                             slot, tcb, runtime->Load32(rdram, ctx, tcb + 0xE0u),
                             runtime->Load32(rdram, ctx, tcb + 0x1A8u),
                             runtime->Load32(rdram, ctx, tcb + 0x1ACu),
                             static_cast<unsigned>(runtime->Load8(rdram, ctx, tcb + 0x1F0u)));
            }

            // Scheduler records, located by TCB pointer. Every record stores its thread's TCB somewhere; finding
            // each one and dumping the same window makes the runnable/linked difference a field-by-field diff
            // between a working thread (slots 2-4) and slot 5.
            static const uint32_t kTcbs[4] = {0x00407580u, 0x00407790u, 0x004079A0u, 0x00407BB0u};
            for (int t = 0; t < 4; ++t)
            {
                for (uint32_t a = 0x0048F000u; a + 4u <= 0x00490000u; a += 4u)
                {
                    if (runtime->Load32(rdram, ctx, a) != kTcbs[t])
                    {
                        continue;
                    }
                    const uint32_t base = (a >= 0x0048F040u) ? (a - 0x40u) : 0x0048F000u;
                    std::fprintf(stderr, "[rec] slot%d tcb=0x%08X found at 0x%08X (window from 0x%08X)\n", t + 2,
                                 kTcbs[t], a, base);
                    for (uint32_t r = 0u; r < 0xA0u; r += 16u)
                    {
                        std::fprintf(stderr, "[rec]   %08X:", base + r);
                        for (uint32_t i = 0u; i < 16u; i += 4u)
                        {
                            std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, base + r + i));
                        }
                        std::fprintf(stderr, "\n");
                    }
                }
            }

            // The threads form a list embedded in the TCBs (references land at +0x1F8/+0x1FC/+0x200), and
            // 0x3DB198 names the CURRENT thread. Dump each TCB's tail so the links and state fields can be
            // compared side by side: that is where runnable-membership is expressed.
            std::fprintf(stderr, "[tail] current-thread@0x3DB198 = 0x%08X | index@0x3DB1A0 = 0x%08X stride@0x3DB1B0 = 0x%08X off@0x3DB1C0 = 0x%08X\n",
                         runtime->Load32(rdram, ctx, 0x003DB198u), runtime->Load32(rdram, ctx, 0x003DB1A0u),
                         runtime->Load32(rdram, ctx, 0x003DB1B0u), runtime->Load32(rdram, ctx, 0x003DB1C0u));
            for (uint32_t slot = 2u; slot <= 5u; ++slot)
            {
                const uint32_t tcb = 0x00407160u + slot * 0x210u;
                std::fprintf(stderr, "[tail] slot%u %08X:", slot, tcb + 0x1E0u);
                for (uint32_t off = 0x1E0u; off < 0x210u; off += 4u)
                {
                    std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, tcb + off));
                }
                std::fprintf(stderr, "\n");
            }
        }
    }

    PS2Runtime::RecompiledFunction gOrdGatePrev = nullptr;

    // FUN_00126368 is the gate that decides whether 0x233E50 calls the yield:
    //   0x233E9C jal func_126368 ; 0x233EA4 beqz $v0, +0x28 (skip yield) ; 0x233EAC jal func_15231C
    // Caller passes a1 = 0, a2 = $s5, a3 = $s4, t0 = $s3. Its return value is the whole decision.
    void orderGateProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t a0 = GPR_U32(ctx, 4);
        const uint32_t a1 = GPR_U32(ctx, 5);
        const uint32_t a2 = GPR_U32(ctx, 6);
        const uint32_t a3 = GPR_U32(ctx, 7);
        const uint32_t t0 = GPR_U32(ctx, 8);
        const uint32_t t1 = GPR_U32(ctx, 9);
        const uint32_t ra = GPR_U32(ctx, 31);
        if (gOrdGatePrev != nullptr)
        {
            gOrdGatePrev(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && sCalls <= 40u)
        {
            std::fprintf(stderr,
                         "[gate] #%u a0=0x%08X a1=0x%08X a2=0x%08X a3=0x%08X t0=0x%08X t1=0x%08X ret=0x%08X ra=0x%08X\n",
                         sCalls, a0, a1, a2, a3, t0, t1, GPR_U32(ctx, 2), ra);
        }
    }

    PS2Runtime::RecompiledFunction gOrdFc0Prev = nullptr;

    // 0x233FC0 - the last call in FUN_00233E50 (jal at 0x233EEC, ra = 0x233EF4). This is where the port's
    // control was left when the submit row's caller was abandoned: [sub2] measured nextpc = 0x233FC0 after
    // 0x2DF590 returned. On hardware the same chain unwinds back to 0x2E0A3C. This probe prints on entry and
    // separately after the call, so a missing "ret" line proves it never returns.
    void orderFc0Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t a0 = GPR_U32(ctx, 4);
        const uint32_t a1 = GPR_U32(ctx, 5);
        const uint32_t ra = GPR_U32(ctx, 31);
        orderEvent("fc0", ctx);
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && sCalls <= 20u)
        {
            std::fprintf(stderr, "[fc0] #%u enter a0=0x%08X a1=0x%08X ra=0x%08X\n", sCalls, a0, a1, ra);
        }
        if (gOrdFc0Prev != nullptr)
        {
            gOrdFc0Prev(rdram, ctx, runtime);
        }
        if (sEnv && sCalls <= 20u)
        {
            std::fprintf(stderr, "[fc0] #%u RETURNED v0=0x%08X nextpc=0x%08X\n", sCalls, GPR_U32(ctx, 2),
                         static_cast<unsigned>(ctx->pc));
        }
    }

    PS2Runtime::RecompiledFunction gOrdG248Prev = nullptr;

    // FUN_00126248 (0x126248..0x126310) - the poll that decides the 0x233FC0 loop.
    //   0x126250 lui s3,0x39 ; 0x126268 lw v0,-0x72D0(s3)   -> *(0x388D30)
    //   0x126278 bnez v0,...  ; 0x126284 v0 = -1             -> returns -1 when that global is zero
    // A -1 (or any nonzero) here takes the bnez at 0x233FDC and skips the yield, so the value of *(0x388D30)
    // is the thing to measure.
    void orderG248Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t a0 = GPR_U32(ctx, 4);
        const uint32_t a1 = GPR_U32(ctx, 5);
        const uint32_t a2 = GPR_U32(ctx, 6);
        const uint32_t g388d30 = runtime->Load32(rdram, ctx, 0x00388D30u);
        if (gOrdG248Prev != nullptr)
        {
            gOrdG248Prev(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && sCalls <= 20u)
        {
            std::fprintf(stderr, "[g248] #%u a0=0x%X a1=0x%X a2=0x%X global388D30=0x%08X ret=0x%08X\n", sCalls, a0, a1, a2,
                         g388d30, GPR_U32(ctx, 2));
        }
    }

    PS2Runtime::RecompiledFunction gOrdE50Prev = nullptr;

    // FUN_00233E50: after 0x233EF4 there are no further calls - only branches and `jr $ra` at 0x233FB8. So the
    // only failure mode is that the function never reaches its own `jr`. This probe logs the caller's ra on entry
    // and the pc left behind on exit; a correct return must leave pc = 0x2DF5DC (the caller's continuation).
    void orderE50Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = GPR_U32(ctx, 31);
        if (gOrdE50Prev != nullptr)
        {
            gOrdE50Prev(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && sCalls <= 10u)
        {
            std::fprintf(stderr, "[e50] #%u enter_ra=0x%08X exit_pc=0x%08X v0=0x%08X (expect 0x002DF5DC)\n", sCalls, ra,
                         static_cast<unsigned>(ctx->pc), GPR_U32(ctx, 2));
        }
    }

    PS2Runtime::RecompiledFunction gOrdEf4Prev = nullptr;

    // Does the runtime RESUME FUN_00233E50 at its interior continuation 0x233EF4 after 0x233FC0 returns?
    // The table is indexed per 4 bytes, so patching this address leaves the row start (0x233E50) untouched - the
    // row-start probe could never see an interior dispatch, which is exactly the blind spot being closed here.
    void orderEf4Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t entryPc = static_cast<uint32_t>(ctx->pc);
        const uint32_t ra = GPR_U32(ctx, 31);
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && sCalls <= 10u)
        {
            std::fprintf(stderr, "[ef4] #%u RESUME entry_pc=0x%08X ra=0x%08X v0=0x%08X v1=0x%08X\n", sCalls, entryPc, ra,
                         GPR_U32(ctx, 2), GPR_U32(ctx, 3));
        }
        if (gOrdEf4Prev != nullptr)
        {
            gOrdEf4Prev(rdram, ctx, runtime);
        }
        if (sEnv && sCalls <= 10u)
        {
            std::fprintf(stderr, "[ef4] #%u exit_pc=0x%08X\n", sCalls, static_cast<unsigned>(ctx->pc));
        }
    }

    PS2Runtime::RecompiledFunction gOrdD5DCPrev = nullptr;

    // Interior continuation of FUN_002DF590 (0x2DF590..0x2DF6D0), immediately after `jal 0x233E50` at 0x2DF5D4.
    // If this is dispatched and exits at 0x2E0A3C, the submit row IS resumed and the "abandoned thread" theory dies.
    //
    // Session 152: the single exit_pc value cannot say *which* instruction left the row, and the row's fall-through
    // and label gotos never reach the dispatch table. So the call is executed inside an armed window
    // (g_tolOrderArm) that records every transfer it makes: source instruction, target, kind, $ra, $sp. The
    // transfer whose target is 0x116A6C names the instruction that actually leaves, and the job-table bytes are
    // read at the same moment so the acceptance criterion (0x2E0A38 payload / 0x2E0A58 release) is checked directly.
    void orderD5DCProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t entryPc = static_cast<uint32_t>(ctx->pc);
        const uint32_t ra = GPR_U32(ctx, 31);
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        const bool log = sEnv && sCalls <= 10u;
        if (log)
        {
            std::fprintf(stderr, "[d5dc] #%u RESUME pc=0x%08X ra=0x%08X sp=0x%08X v0=0x%08X slot[0x417510]=0x%08X\n", sCalls,
                         entryPc, ra, GPR_U32(ctx, 29), GPR_U32(ctx, 2),
                         runtime->Load32(rdram, ctx, 0x00417510u));
        }

        const uint32_t seenBefore = g_tolOrderSeen;
        const bool outermost = (g_tolOrderArm == 0);
        if (outermost)
        {
            g_tolOrderSeen = 0u;
        }
        ++g_tolOrderArm;
        if (gOrdD5DCPrev != nullptr)
        {
            gOrdD5DCPrev(rdram, ctx, runtime);
        }
        --g_tolOrderArm;

        if (log)
        {
            const uint32_t first = outermost ? 0u : seenBefore;
            const uint32_t last = g_tolOrderSeen < 256u ? g_tolOrderSeen : 256u;
            static const char *kKind[5] = {"J", "CALL", "JR", "JR-CALL", "RET"};
            std::fprintf(stderr, "[d5dc] #%u transfers=%u%s\n", sCalls, last - first,
                         (g_tolOrderSeen >= 256u) ? " (ring full - truncated)" : "");
            for (uint32_t i = first; i < last; ++i)
            {
                const int32_t k = g_tolOrderKind[i];
                std::fprintf(stderr, "[d5dc]   [%u] 0x%08X -> 0x%08X %-7s ra=0x%08X sp=0x%08X\n", i, g_tolOrderSrc[i],
                             g_tolOrderTgt[i], (k >= 0 && k < 5) ? kKind[k] : "?", g_tolOrderRa[i], g_tolOrderSp[i]);
            }
            const uint8_t status = static_cast<uint8_t>(runtime->Load8(rdram, ctx, 0x004E9140u));
            const uint16_t payload = static_cast<uint16_t>(runtime->Load16(rdram, ctx, 0x004E9146u));
            std::fprintf(stderr,
                         "[d5dc] #%u exit_pc=0x%08X (expect 0x002E0A3C) job[0] status=0x%02X payload=0x%04X\n", sCalls,
                         static_cast<unsigned>(ctx->pc), static_cast<unsigned>(status),
                         static_cast<unsigned>(payload));
        }
    }

    PS2Runtime::RecompiledFunction gOrdD0B0Prev = nullptr;

    // FUN_002DF590's last call is 0x2DF0B0 at 0x2DF6A8; only `b`/`nop` separate it from the final `jr $ra` at
    // 0x2DF6C8 (which is reached by fall-through and therefore cannot be hooked). So the $ra present when this
    // call returns is the value the jr will use - that is the comparison against the 0x2E0A3C captured at entry.
    void orderD0B0Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t raIn = GPR_U32(ctx, 31);
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && sCalls <= 10u)
        {
            std::fprintf(stderr, "[d0b0] #%u enter ra=0x%08X\n", sCalls, raIn);
        }
        if (gOrdD0B0Prev != nullptr)
        {
            gOrdD0B0Prev(rdram, ctx, runtime);
        }
        if (sEnv && sCalls <= 10u)
        {
            std::fprintf(stderr, "[d0b0] #%u exit  ra=0x%08X v0=0x%08X (jr will use this ra)\n", sCalls,
                         GPR_U32(ctx, 31), GPR_U32(ctx, 2));
        }
    }

    PS2Runtime::RecompiledFunction gJobSlot6Prev = nullptr;

    void jobTableSlot6Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t s0 = GPR_U32(ctx, 16);
        const uint32_t field = 0x004E9146u + s0;
        const bool inRange = (field + 2u < PS2_RAM_SIZE);
        const uint16_t before = inRange ? static_cast<uint16_t>(runtime->Load16(rdram, ctx, field)) : 0u;
        if (gJobSlot6Prev != nullptr)
        {
            gJobSlot6Prev(rdram, ctx, runtime);
        }
        const uint16_t after = inRange ? static_cast<uint16_t>(runtime->Load16(rdram, ctx, field)) : 0u;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 40u || before != after || (sCalls % 2000u) == 0u)
        {
            std::fprintf(stderr, "[jobslot6] #%u s0=0x%X field=0x%08X %04X -> %04X v1=0x%04X a3=0x%X ra=0x%08X\n",
                         sCalls, s0, field, static_cast<unsigned>(before), static_cast<unsigned>(after),
                         static_cast<unsigned>(GPR_U32(ctx, 3)), GPR_U32(ctx, 7), GPR_U32(ctx, 31));
        }
    }
    //
    // The runtime-side watch was on the wrong path: WRITE8/16/32 macros write plain RAM through FAST_WRITE8 and
    // never call PS2Runtime::StoreN, so a watch there only sees special addresses - which is why it reported zero
    // writers while 0x2DEF60 provably ran with a0 = 0x4E9140. These are game-function overrides instead, which is
    // both the honest measurement and where a fix belongs.
    //
    // 0x2DEF60(entry)  - generic status poked: reads *(u8*)entry, masks, writes it back, then entry+6.
    // 0x2E1D30         - tail row of FUN_002E1A40 (row 0x2E1A40..0x2E1D30); nothing calls it directly, it is only
    //                    reachable by falling out of that row, so its wrapper is the test of whether the setter
    //                    body runs at all.
    PS2Runtime::RecompiledFunction gJobPokePrev = nullptr;
    PS2Runtime::RecompiledFunction gJobTailPrev = nullptr;

    void jobTablePokeProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t entry = GPR_U32(ctx, 4);
        const bool inTable = (entry >= 0x004E9140u && entry < 0x004E93B0u);
        const uint8_t before = inTable ? runtime->Load8(rdram, ctx, entry) : 0u;
        if (gJobPokePrev != nullptr)
        {
            gJobPokePrev(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_JOBTABLE") != nullptr;
        if (!sEnv)
        {
            return;
        }
        const uint8_t after = inTable ? runtime->Load8(rdram, ctx, entry) : 0u;
        static uint32_t sCalls = 0u;
        static uint32_t sChanges = 0u;
        ++sCalls;
        if (before != after)
        {
            ++sChanges;
        }
        if (sCalls <= 40u || before != after || (sCalls % 2000u) == 0u)
        {
            std::fprintf(stderr, "[jobpoke] #%u entry=0x%08X slot=%u status %u -> %u ra=0x%08X changes=%u\n", sCalls,
                         entry, inTable ? (entry - 0x004E9140u) / 0x18u : 0u, static_cast<unsigned>(before),
                         static_cast<unsigned>(after), GPR_U32(ctx, 31), sChanges);
        }
    }

    void jobTableTailProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gJobTailPrev != nullptr)
        {
            gJobTailPrev(rdram, ctx, runtime);
        }
        static const bool sEnv = std::getenv("TOL_TRACE_JOBTABLE") != nullptr;
        if (!sEnv)
        {
            return;
        }
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 40u || (sCalls % 2000u) == 0u)
        {
            std::fprintf(stderr, "[jobtail] #%u a0=0x%08X status0=%u ra=0x%08X\n", sCalls, GPR_U32(ctx, 4),
                         static_cast<unsigned>(runtime->Load8(rdram, ctx, 0x004E9140u)), GPR_U32(ctx, 31));
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // 0x2E07D0(index) - the real bit-1 producer (found by reading the row, not by xref)
    //
    //   a2 = 0x4E9140 + index*0x18          // (a0*2 + a0) << 3
    //   a1 = *(u8*)a2                        // status byte
    //   v0 = bit1(a1)                        // dsll32 a1,30 / dsrl32 v0,31
    //   if (v0 == 0) { a1 &= ~2; a1 |= 2; *(u8*)a2 = a1; return 1; }   // test-and-set, sb at 0x2E0814
    //   return 0;                                                       // already set
    //
    // This is why the family was invisible to xrefs: the wrappers 0x2E1F00..0x2E2240 all `jal 0x2E07D0`, and
    // the producer is this leaf, not the rows the table dump pointed at. The port enters it once with index 0,
    // which by this code must leave 0x02 at 0x4E9140 - so the probe below measures whether the sb lands.
    PS2Runtime::RecompiledFunction gJobRefPrev = nullptr;

    void jobTableRefProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t index = GPR_U32(ctx, 4);
        const uint32_t entry = 0x004E9140u + (index * 0x18u);
        const bool inTable = (entry + 0x18u <= 0x004E93B0u);
        const uint8_t before = inTable ? runtime->Load8(rdram, ctx, entry) : 0u;
        orderEvent("claim", ctx);
        if (gJobRefPrev != nullptr)
        {
            gJobRefPrev(rdram, ctx, runtime);
        }
        const uint8_t after = inTable ? runtime->Load8(rdram, ctx, entry) : 0u;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 60u || before != after)
        {
            std::fprintf(stderr, "[jobref] #%u index=%u entry=0x%08X status %02X -> %02X bit1=%u ret=%u ra=0x%08X\n",
                         sCalls, index, entry, static_cast<unsigned>(before), static_cast<unsigned>(after),
                         static_cast<unsigned>((after >> 1) & 1u), GPR_U32(ctx, 2), GPR_U32(ctx, 31));
        }
    }

    //
    // The AppCell loader polls job 0x63D850 (TCB 0x407580) and that job's step FUN_00204690 polls 0x63D890
    // (TCB 0x4079A0), so the whole boot waits on the guest tasks those blocks describe. The app job
    // (step 0x366090) parks at 0x3661DC in `while (*(u8*)(s1 + 8) != 0) { ...; yield(); }`, and `s1` is the object
    // FUN_003654B0 builds: vtable 0x3DA320 (slot +0x0C is the one-instruction accessor 0x205F80, `lbu $v0,8($a0)`),
    // outer phase at +0x70 / next at +0x72, inner phase at +0x74, child at +0x18, and the handle from
    // FUN_001C0390 at +0x21C. Its per-iteration update is vtable+0x38 = this function, so sampling it shows
    // whether the phase advances at all and what the wait byte does.
    PS2Runtime::RecompiledFunction gJobObjPrev = nullptr;

    void jobObjProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = GPR_U32(ctx, 4);
        // One-shot: what does the job table actually contain while this object waits on it? 0x4E9140 is past the
        // ELF's file image (filesz ends at 0x3DAF80), so it is .bss and starts zero; if no guest store ever lands
        // there (TOL_WATCH_JOBTABLE shows none) the table is still all zero at this moment and FUN_002E0820 can
        // never report a set bit 1.
        {
            static bool sDumpedTable = false;
            if (!sDumpedTable)
            {
                sDumpedTable = true;
                std::fprintf(stderr, "[jobtable] dump @0x004E9140 (first wait):");
                for (uint32_t i = 0u; i < 0x30u; i += 4u)
                {
                    std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, 0x004E9140u + i));
                }
                std::fprintf(stderr, "\n");
            }
        }
        if (gJobObjPrev != nullptr)
        {
            gJobObjPrev(rdram, ctx, runtime);
        }
        static const bool sJobEnv = std::getenv("TOL_TRACE_SCRIPT") != nullptr;
        if (!sJobEnv)
        {
            return;
        }
        static uint32_t sJobLogs = 0u;
        ++sJobLogs;
        if (sJobLogs > 20u && (sJobLogs % 4000u) != 0u)
        {
            return;
        }
        if (obj < 0x00100000u || obj + 0x220u >= PS2_RAM_SIZE)
        {
            std::fprintf(stderr, "[jobobj] #%u obj=0x%08X (out of range)\n", sJobLogs, obj);
            return;
        }
        const uint8_t jt0 = runtime->Load8(rdram, ctx, 0x004E9140u);
        std::fprintf(stderr,
                     "[jobobj] #%u obj=0x%08X vt=0x%08X state=%u phase=%u next=%u inner=%u child=0x%08X "
                     "job=0x%08X ret=0x%08X jt0=%02X bit1=%u | +78=%d +7C=%d +84=%u child+0=%08X child+4=%08X\n",
                     sJobLogs, obj, runtime->Load32(rdram, ctx, obj),
                     static_cast<unsigned>(runtime->Load8(rdram, ctx, obj + 8u)),
                     static_cast<unsigned>(runtime->Load16(rdram, ctx, obj + 0x70u)),
                     static_cast<unsigned>(runtime->Load16(rdram, ctx, obj + 0x72u)),
                     runtime->Load32(rdram, ctx, obj + 0x74u), runtime->Load32(rdram, ctx, obj + 0x18u),
                     runtime->Load32(rdram, ctx, obj + 0x21Cu), GPR_U32(ctx, 2),
                     static_cast<unsigned>(jt0), static_cast<unsigned>((jt0 >> 1) & 1u),
                     static_cast<int32_t>(runtime->Load32(rdram, ctx, obj + 0x78u)),
                     static_cast<int32_t>(runtime->Load32(rdram, ctx, obj + 0x7Cu)),
                     static_cast<unsigned>(runtime->Load16(rdram, ctx, obj + 0x84u)),
                     runtime->Load32(rdram, ctx, runtime->Load32(rdram, ctx, obj + 0x18u)),
                     runtime->Load32(rdram, ctx, runtime->Load32(rdram, ctx, obj + 0x18u) + 4u));
    }

    // ---------------------------------------------------------------------------------------------------------
    // TRANSFER QUEUE PUMP (always installed) - fix.
    //
    // FUN_001f8be0 queues asset transfers at 0x4A72C0 and links them through the head at gp-0x7860
    // (0x003DB390). Worker 2 (0x1F84B0) is what drains that queue: its loop loads the head and dispatches
    // 0x1F8530 / 0x1F87C0 per descriptor. This port enters guest thread entries only once, so nothing ever
    // drains the queue: the boot script transfer (id 0, 1,252,176 bytes into 0x01523010) is queued but never
    // performed, leaving the script buffer zeroed and the startup blocked in FUN_001EC670. Pump worker 2 from
    // the I/O wait function, which every load wait loop calls on each iteration.
    constexpr uint32_t kIoPumpPc = 0x0019A080u;
    constexpr uint32_t kTransferQueueHead = 0x003DB390u;
    PS2Runtime::RecompiledFunction gIoPumpPrev = nullptr;
    uint32_t gTransferPumps = 0u;

    void ioPumpProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static bool sBusy = false;
        if (!sBusy)
        {
            const uint32_t head = runtime->Load32(rdram, ctx, kTransferQueueHead);
            if (head >= 0x00100000u && head < PS2_RAM_SIZE)
            {
                PS2Runtime::RecompiledFunction worker = runtime->lookupFunction(0x001F84B0u);
                if (worker != nullptr)
                {
                    sBusy = true;
                    const uint32_t savedRa = GPR_U32(ctx, 31);
                    ++gTransferPumps;
                    if (std::getenv("TOL_TRACE_LOAD") != nullptr && gTransferPumps <= 8u)
                    {
                        std::fprintf(stderr, "[load] pumping transfer queue head=0x%08X (pump %u)\n", head,
                                     gTransferPumps);
                    }
                    ctx->pc = 0x001F84B0u;
                    worker(rdram, ctx, runtime);
                    const bool bailed = (ctx->pc != savedRa);
                    SET_GPR_U32(ctx, 31, savedRa);
                    sBusy = false;
                    if (bailed)
                    {
                        // The transfer handler was preempted: the worker returned without running its
                        // epilogue and left ctx->pc at the resume point (guest frame intact). Hand control
                        // back to the runtime there instead of running the I/O pump over it.
                        return;
                    }
                }
            }
        }
        if (gIoPumpPrev != nullptr)
            gIoPumpPrev(rdram, ctx, runtime);
    }

    // ---------------------------------------------------------------------------------------------------------
    // PRIO-4 PUMP FROM THE I/O WAIT (TOL_PUMP_PRIO4=1) - experiment.
    //
    // The startup asset chain (FUN_001EC670) pumps only priorities 0/1 on every wait iteration, so the AppCell
    // loader daemon (slot 3, priority 4) cannot run while the assets load (session 116: exactly one ff0(4) in a
    // 60 s run, and the loader row is entered once and never resumed at its poll). Every one of those wait
    // loops calls FUN_0019A080 (the CRI/DVCI I/O wait) each iteration, so pumping priority 4 from there gives
    // the daemon the same cadence the frame loop would. Opt-in so it can be A/B'd, and re-entry guarded
    // because the pump itself can reach the I/O wait.
    constexpr uint32_t kPrio4PumpPc = 0x00151FF0u;
    constexpr uint32_t kPrio4Sentinel = 0xFFFFFFF0u;
    PS2Runtime::RecompiledFunction gIoWaitPrio4Prev = nullptr;
    uint32_t gPrio4Pumps = 0u;

    void ioWaitPrio4Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static bool sInPump = false;
        static const bool enabled = std::getenv("TOL_PUMP_PRIO4") != nullptr;
        const uint32_t callerRa = GPR_U32(ctx, 31);

        // Pump first, at the call boundary: the microkernel's own pumps run between guest calls, and the wait's
        // body leaves pc at an inner call handoff when it bails, so "after prev" is not a safe point.
        if (enabled && !sInPump)
        {
            PS2Runtime::RecompiledFunction pump = runtime->lookupFunction(kPrio4PumpPc);
            if (pump != nullptr)
            {
                sInPump = true;
                ++gPrio4Pumps;
                SET_GPR_U32(ctx, 4, 4u); // FUN_00151FF0's priority argument
                SET_GPR_U32(ctx, 31, kPrio4Sentinel);
                ctx->pc = kPrio4PumpPc;
                pump(rdram, ctx, runtime);
                sInPump = false;
                if (std::getenv("TOL_TRACE_LOAD") != nullptr)
                {
                    static uint32_t sLogged = 0u;
                    ++sLogged;
                    if (sLogged <= 8u || (sLogged % 500u) == 0u)
                        std::fprintf(stderr, "[prio4pump] #%u total=%u ra=0x%08X pc=0x%08X\n", sLogged, gPrio4Pumps,
                                     callerRa, ctx->pc);
                }
                if (ctx->pc != kPrio4Sentinel)
                {
                    // The pump switched to another guest context; keep that pc and do not run the wait over it.
                    SET_GPR_U32(ctx, 31, callerRa);
                    return;
                }
            }
        }

        SET_GPR_U32(ctx, 31, callerRa);
        ctx->pc = 0x0019A080u;
        if (gIoWaitPrio4Prev != nullptr)
            gIoWaitPrio4Prev(rdram, ctx, runtime);
    }

    // ---------------------------------------------------------------------------------------------------------
    // NOTES: injecting prio-4 pumps is NOT safe (session 117).
    //
    // Two experiments were tried to give the AppCell daemon the cadence the frame loop would, because the boot's
    // wait loops only pump priorities 0/1:
    //   * mirror prio 4 after every other priority pump (wrapping FUN_00151FF0);
    //   * pump prio 4 at the ADXF pump entry (0x197940) with a full R5900Context snapshot/restore.
    // Both look plausible on paper but both corrupt guest state: FUN_00151FF0 switches contexts through
    // FUN_00152200, so the interrupted thread's registers are replaced by the scheduled thread's, and restoring
    // them afterwards leaves whatever the guest scheduler was mid-way through invalid. Measured result of the
    // ADXF variant: the daemon was entered (turn #12, resume 0x164F80) and ~270 pumps ran, then the guest died
    // with `Unhandled SPECIAL instruction: 0x1 at 0x393234` (executing data). Same family as the session 84-94
    // scheduler experiments.
    //
    // Conclusion: do not emulate the scheduler by injecting pumps. The guest's own run loop must be driven by
    // the guest. The remaining question is why the guest stops invoking it (see the pump-body probe below).
    // TOL_PUMP_PRIO4 remains only for the safe I/O-wait variant (ioWaitPrio4Probe).

    // PUMP-BODY TIMING (TOL_STALL_DUMP=1): FUN_00151E90 is the run loop. Log every entry/return with elapsed
    // microseconds and the turn counter, so "the pump returned and nobody called it again" is distinguished
    // from "the pump is still inside".
    constexpr uint32_t kGreenPumpPc = 0x00151E90u;
    PS2Runtime::RecompiledFunction gGreenPumpPrev = nullptr;
    uint32_t gGreenPumpCalls = 0u;

    void greenPumpBodyProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        using clock = std::chrono::steady_clock;
        static uint32_t sCalls = 0u;
        ++sCalls;
        ++gGreenPumpCalls;
        const uint32_t prio = GPR_U32(ctx, 4);
        const auto start = clock::now();
        if (gGreenPumpPrev != nullptr)
            gGreenPumpPrev(rdram, ctx, runtime);
        const double us = std::chrono::duration<double, std::micro>(clock::now() - start).count();
        if (sCalls <= 12u || (sCalls % 50u) == 0u)
            std::fprintf(stderr, "[pumpbody] #%u prio=%u us=%.0f ra=0x%08X pc=0x%08X\n", sCalls, prio, us,
                         GPR_U32(ctx, 31), ctx->pc);
    }

    void installGreenPumpBodyProbe(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_STALL_DUMP") == nullptr)
            return;
        PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(kGreenPumpPc);
        if (fn == nullptr)
            return;
        gGreenPumpPrev = fn;
        runtime.replaceFunction(kGreenPumpPc, &greenPumpBodyProbe);
    }

    // JOB-STEP RETURN ADDRESS (TOL_STALL_DUMP=1): the main EE thread parks because the job-step chain ends with
    // `jr ra` and ra == 0. FUN_00366090 is that step; 0x366090 is its entry (dispatched through the step thunk)
    // and 0x366168 is a resume target inside it. Log ra/sp at both so "was ra already 0 on entry, or lost in
    // the frame?" is measured.
    PS2Runtime::RecompiledFunction gJobStepEntryPrev = nullptr;
    PS2Runtime::RecompiledFunction gJobStepResumePrev = nullptr;
    PS2Runtime::RecompiledFunction gJobEpiloguePrev = nullptr;
    PS2Runtime::RecompiledFunction gJobWrapperTailPrev = nullptr;
    void jobStepEntryProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 12u)
            std::fprintf(stderr, "[job366090] #%u ra=0x%08X sp=0x%08X s1=0x%08X s2=0x%08X\n", sCalls,
                         GPR_U32(ctx, 31), GPR_U32(ctx, 29), GPR_U32(ctx, 17), GPR_U32(ctx, 18));
        if (gJobStepEntryPrev != nullptr)
            gJobStepEntryPrev(rdram, ctx, runtime);
    }
    void jobStepResumeProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 12u)
            std::fprintf(stderr, "[job366168] #%u ra=0x%08X sp=0x%08X s1=0x%08X frameRa=0x%08X\n", sCalls,
                         GPR_U32(ctx, 31), GPR_U32(ctx, 29), GPR_U32(ctx, 17),
                         runtime->Load32(rdram, ctx, GPR_U32(ctx, 29) + 0x30u));
        if (gJobStepResumePrev != nullptr)
            gJobStepResumePrev(rdram, ctx, runtime);
    }

    void jobEpilogueProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t sp = GPR_U32(ctx, 29);
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 12u)
            std::fprintf(stderr, "[jobepilogue] #%u ra=0x%08X sp=0x%08X frameRa=0x%08X\n", sCalls,
                         GPR_U32(ctx, 31), sp,
                         (sp >= 0x00100000u && sp + 0x34u < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, sp + 0x30u)
                                                                         : 0u);
        if (gJobEpiloguePrev != nullptr)
            gJobEpiloguePrev(rdram, ctx, runtime);
    }

    void jobWrapperTailProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t sp = GPR_U32(ctx, 29);
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 12u)
            std::fprintf(stderr, "[jobwraptail] #%u ra=0x%08X sp=0x%08X frameRa=0x%08X\n", sCalls,
                         GPR_U32(ctx, 31), sp,
                         (sp >= 0x00100000u && sp + 0x4u < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, sp) : 0u);
        if (gJobWrapperTailPrev != nullptr)
            gJobWrapperTailPrev(rdram, ctx, runtime);
    }

    void installJobStepReturnProbe(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_STALL_DUMP") == nullptr)
            return;
        PS2Runtime::RecompiledFunction entry = runtime.lookupFunction(0x00366090u);
        if (entry != nullptr)
        {
            gJobStepEntryPrev = entry;
            runtime.replaceFunction(0x00366090u, &jobStepEntryProbe);
        }
        PS2Runtime::RecompiledFunction resume = runtime.lookupFunction(0x00366168u);
        if (resume != nullptr)
        {
            gJobStepResumePrev = resume;
            runtime.replaceFunction(0x00366168u, &jobStepResumeProbe);
        }
        // The two return points that matter: the job step's epilogue (0x3662B4, a resume target because it is
        // reached after the two 0x15231C yields) and the step wrapper's tail (0x165238, resume after its yield).
        PS2Runtime::RecompiledFunction epi = runtime.lookupFunction(0x003662B4u);
        if (epi != nullptr)
        {
            gJobEpiloguePrev = epi;
            runtime.replaceFunction(0x003662B4u, &jobEpilogueProbe);
        }
        PS2Runtime::RecompiledFunction wrapTail = runtime.lookupFunction(0x00165238u);
        if (wrapTail != nullptr)
        {
            gJobWrapperTailPrev = wrapTail;
            runtime.replaceFunction(0x00165238u, &jobWrapperTailProbe);
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // SCRIPT CONTEXT PROBE (TOL_TRACE_SCRIPT=1) - diagnostic.
    //
    // A script handle is a packed 64-bit value: low 32 bits = pointer to the command block, high 32 bits = the
    // current command index. `count` is the block's first word. The API is
    //   thunk 0x1F7340 -> FUN_001f88f0(handle) = !(index < count)      ("finished")
    //   thunk 0x1F7350 -> FUN_001f8920(handle) = *(u32*)(base+0x10+index*0x10)  ("peek next opcode")
    //   thunk 0x1F7370 -> FUN_001f89a0(handle) = (index + 1) packed     ("advance")
    // The dispatcher FUN_001ECBE0 spins when `status` never becomes non-zero, so print the live base/index/count
    // and the peeked opcode: a frozen index and a bogus count look completely different here.
    constexpr uint32_t kScriptStatusPc = 0x001F7340u;   // thunk_FUN_001f88f0
    constexpr uint32_t kScriptPeekPc = 0x001F7350u;     // thunk_FUN_001f8920
    constexpr uint32_t kScriptAdvancePc = 0x001F7370u;  // thunk_FUN_001f89a0
    PS2Runtime::RecompiledFunction gScriptStatusPrev = nullptr;
    PS2Runtime::RecompiledFunction gScriptPeekPrev = nullptr;
    PS2Runtime::RecompiledFunction gScriptAdvancePrev = nullptr;

    bool scriptTraceEnabled()
    {
        static const bool enabled = std::getenv("TOL_TRACE_SCRIPT") != nullptr;
        return enabled;
    }

    // FUN_001f88f0 is the script "finished?" predicate: it loads `count` from the command block and returns
    // !(index < count). A dispatcher can be handed a **null** command block (object field +0x10 == 0), in which
    // case the packed handle is (index << 32) | 0 and `count` is read from guest address 0, which holds
    // 0x3F800000 (1065353216). The dispatcher then has to walk a billion command indices before it reports
    // "finished" - observed as a permanent spin at 0x1ECC40 in FUN_001ECBE0 with base=0x00000000 and
    // count=0x3F800000. A null block has no commands, so report finished immediately. The guard is applied in
    // scriptStatusProbe, which is installed on the 0x1F7340 thunk that the dispatchers actually call.

    void scriptDump(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const char *tag, uint32_t seq,
                    uint64_t handle, uint32_t extra)
    {
        const uint32_t base = static_cast<uint32_t>(handle);
        const uint32_t index = static_cast<uint32_t>(handle >> 32);
        uint32_t count = 0u;
        // Guest RAM starts at 0, so a null base is a *valid* read - it just reads whatever sits at address 0.
        // Reporting it as unreadable previously hid the fact that the stalled dispatcher is running on a null
        // handle.
        const bool readable = (base & 3u) == 0u && base < PS2_RAM_SIZE;
        if (readable)
            count = runtime->Load32(rdram, ctx, base);
        std::fprintf(stderr,
                     "[script] %s #%u handle=%016llX base=0x%08X index=%u count=%u readable=%u extra=0x%08X\n",
                     tag, seq, static_cast<unsigned long long>(handle), base, index, count,
                     readable ? 1u : 0u, extra);

        // Command records: 16 bytes each at base + 0x10 + index*0x10 (layout pinned in session 86; the
        // opcode peek is that address). Print the neighbourhood of the current index once per index so the
        // command the dispatcher is parked on is visible.
        if (readable && scriptTraceEnabled())
        {
            static uint32_t sLastDumpedIndex = 0xFFFFFFFFu;
            if (index != sLastDumpedIndex && index >= 12u && index <= 24u)
            {
                sLastDumpedIndex = index;
                for (int32_t d = -1; d <= 2; ++d)
                {
                    const int32_t i = static_cast<int32_t>(index) + d;
                    if (i < 0)
                        continue;
                    const uint32_t rec = base + 0x10u + static_cast<uint32_t>(i) * 0x10u;
                    std::fprintf(stderr, "[script]    rec[%d] @0x%08X: %08X %08X %08X %08X\n", i, rec,
                                 runtime->Load32(rdram, ctx, rec), runtime->Load32(rdram, ctx, rec + 4u),
                                 runtime->Load32(rdram, ctx, rec + 8u), runtime->Load32(rdram, ctx, rec + 12u));
                }
            }
        }
    }

    void scriptStatusProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint64_t handle = GPR_U64(ctx, 4);
        static uint32_t sCalls = 0u;
        static uint32_t sNullBlocks = 0u;
        ++sCalls;

        // Null command block: (index << 32) | 0. Reporting "finished" here is what stops the dispatcher's
        // billion-iteration walk; see scriptStatusGuard for the full explanation.
        if (GPR_U32(ctx, 4) == 0u)
        {
            ++sNullBlocks;
            if (scriptTraceEnabled() && (sCalls <= 16u || sNullBlocks <= 5u))
            {
                std::fprintf(stderr,
                             "[script] status #%u null command block -> finished (ra=0x%08X, null-hits=%u)\n",
                             sCalls, GPR_U32(ctx, 31), sNullBlocks);
            }
            SET_GPR_S32(ctx, 2, 1);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }

        if (scriptTraceEnabled() && (sCalls <= 16u || (sCalls % 500u) == 0u))
            scriptDump(rdram, ctx, runtime, "status ", sCalls, handle, 0u);
        if (gScriptStatusPrev != nullptr)
            gScriptStatusPrev(rdram, ctx, runtime);
        if (scriptTraceEnabled() && (sCalls <= 24u || (sCalls % 500u) == 0u))
            std::fprintf(stderr, "[script] status-ret #%u -> 0x%08X\n", sCalls, GPR_U32(ctx, 2));
    }

    void scriptPeekProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint64_t handle = GPR_U64(ctx, 4);
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (const char *mixPath = std::getenv("TOL_DUMP_MIX"))
        {
            static bool sMixDumped = false;
            if (!sMixDumped && sCalls == 8u)
            {
                sMixDumped = true;
                if (std::FILE *mf = std::fopen(mixPath, "wb"))
                {
                    for (uint32_t i = 0u; i < 0x81000u; ++i)
                    {
                        const uint8_t byte = runtime->Load8(rdram, ctx, 0x01523010u + i);
                        std::fwrite(&byte, 1u, 1u, mf);
                    }
                    std::fclose(mf);
                    std::fprintf(stderr, "[script] dumped MIX window 0x1523010..0x15A4010 -> %s\n", mixPath);
                }
            }
        }
        const bool log = scriptTraceEnabled() && (sCalls <= 16u || (sCalls % 500u) == 0u);
        if (log)
            scriptDump(rdram, ctx, runtime, "peek   ", sCalls, handle, 0u);
        if (gScriptPeekPrev != nullptr)
            gScriptPeekPrev(rdram, ctx, runtime);
        if (log)
            std::fprintf(stderr, "[script] peek   #%u -> opcode=0x%08X\n", sCalls, GPR_U32(ctx, 2));
    }

    void scriptAdvanceProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint64_t handle = GPR_U64(ctx, 4);
        static uint32_t sCalls = 0u;
        ++sCalls;
        const bool log = scriptTraceEnabled() && (sCalls <= 16u || (sCalls % 500u) == 0u);
        if (log)
            scriptDump(rdram, ctx, runtime, "advance", sCalls, handle, 0u);
        if (gScriptAdvancePrev != nullptr)
            gScriptAdvancePrev(rdram, ctx, runtime);
        if (log)
        {
            const uint64_t after = GPR_U64(ctx, 2);
            std::fprintf(stderr, "[script] advance #%u -> handle=%016llX (index %u -> %u)\n", sCalls,
                         static_cast<unsigned long long>(after), static_cast<uint32_t>(handle >> 32),
                         static_cast<uint32_t>(after >> 32));
        }
    }

    // Which host thread drives the script dispatcher? FUN_001ECBE0 is called from FUN_001edf80 (the
    // 16-slot object loop), reached from FUN_001ee060, which the loader (FUN_00164f80) calls - and
    // FUN_00164ea0 creates that thread with entry 0x164f80 at priority 0. These probes name the tid.
    PS2Runtime::RecompiledFunction gDispatchPrev = nullptr;
    PS2Runtime::RecompiledFunction gSlotLoopPrev = nullptr;
    PS2Runtime::RecompiledFunction gLoaderEntryPrev = nullptr;
    PS2Runtime::RecompiledFunction gLoaderStartPrev = nullptr;
    uint32_t gDispatchCalls = 0u;

    void scriptDispatchProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t ra = GPR_U32(ctx, 31);
        const int tid = runtime->eeScheduler().currentThreadId();
        if (gDispatchPrev != nullptr)
            gDispatchPrev(rdram, ctx, runtime);
        ++sCalls;
        if (sCalls <= 12u || (sCalls % 256u) == 0u)
            std::fprintf(stderr, "[script] dispatch #%u tid=%d ra=0x%08X\n", sCalls, tid, ra);
    }

    void scriptSlotLoopProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t ra = GPR_U32(ctx, 31);
        const uint32_t arg = GPR_U32(ctx, 4);
        const int tid = runtime->eeScheduler().currentThreadId();
        if (gSlotLoopPrev != nullptr)
            gSlotLoopPrev(rdram, ctx, runtime);
        ++sCalls;
        if (sCalls <= 12u || (sCalls % 256u) == 0u)
        {
            std::fprintf(stderr, "[script] slot-loop #%u tid=%d ra=0x%08X a0=0x%08X slots:", sCalls, tid, ra, arg);
            for (uint32_t s = 0u; s < 4u; ++s)
            {
                std::fprintf(stderr, " [%u]", s);
                for (uint32_t f = 0u; f < 5u; ++f)
                    std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, 0x004A5840u + s * 0x24u + f * 4u));
            }
            std::fprintf(stderr, "\n");
        }
    }

    PS2Runtime::RecompiledFunction gTaskFindPrev = nullptr;
    PS2Runtime::RecompiledFunction gLoaderPollPrev = nullptr;
    PS2Runtime::RecompiledFunction gLoopRunPrev = nullptr;
    PS2Runtime::RecompiledFunction gLoopE3b0Prev = nullptr;
    PS2Runtime::RecompiledFunction gLoopD230Prev = nullptr;

    void loopRunProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t prio = GPR_U32(ctx, 4);
        const uint32_t ra = GPR_U32(ctx, 31);
        if (prio == 4u)
            std::fprintf(stderr, "[prio4] enter\n");
        if (gLoopRunPrev != nullptr)
            gLoopRunPrev(rdram, ctx, runtime);
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 300u)
            std::fprintf(stderr, "[loop] ff0(%u) ra=0x%08X\n", prio, ra);
        if (prio == 4u)
        {
            // The AppCell loader daemon is slot 3. If it is ready but never runs, its state/resume pc says why.
            static uint32_t sPrio4 = 0u;
            ++sPrio4;
            const uint32_t tcb = 0x00407790u;
            std::fprintf(stderr,
                         "[prio4] #%u slot3 state=%u prio=%u started=%u linkNext=0x%08X linkPrev=0x%08X "
                         "resume=0x%08X entry=0x%08X ra=0x%08X ctx=%u\n",
                         sPrio4, static_cast<unsigned>(runtime->Load8(rdram, ctx, tcb + 0x1F0u)),
                         static_cast<unsigned>(runtime->Load8(rdram, ctx, tcb + 0x1F1u)),
                         static_cast<unsigned>(runtime->Load8(rdram, ctx, tcb + 0x1F3u)),
                         runtime->Load32(rdram, ctx, tcb + 0x1F8u), runtime->Load32(rdram, ctx, tcb + 0x1FCu),
                         runtime->Load32(rdram, ctx, tcb + 0x1B4u), runtime->Load32(rdram, ctx, tcb + 0x1B0u),
                         ra, static_cast<unsigned>(runtime->Load8(rdram, ctx, tcb + 0x1ACu)));
            std::fprintf(stderr, "[prio4]   ready0=%u ready4=%u table4=%u\n",
                         runtime->Load16(rdram, ctx, 0x0048F570u), runtime->Load16(rdram, ctx, 0x0048F578u),
                         runtime->Load16(rdram, ctx, 0x0048F570u + 4u * 2u));
        }
    }

    void loopE3b0Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gLoopE3b0Prev != nullptr)
            gLoopE3b0Prev(rdram, ctx, runtime);
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 120u)
            std::fprintf(stderr, "[loop] e3b0\n");
    }

    void loopD230Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gLoopD230Prev != nullptr)
            gLoopD230Prev(rdram, ctx, runtime);
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 120u)
            std::fprintf(stderr, "[loop] d230\n");
    }
    PS2Runtime::RecompiledFunction gTaskRunPrev = nullptr;
    void taskRunProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t id = GPR_U32(ctx, 4);
        const uint32_t ra = GPR_U32(ctx, 31);
        static uint32_t sCalls = 0u;
        if (id == 0x00407580u && sCalls < 120u)
        {
            ++sCalls;
            std::fprintf(stderr, "[run] enter slot2 id=0x%08X ra=0x%08X\n", id, ra);
        }
        if (gTaskRunPrev != nullptr)
            gTaskRunPrev(rdram, ctx, runtime);
        if (id == 0x00407580u && sCalls < 120u)
            std::fprintf(stderr, "[run] leave slot2\n");
    }

    PS2Runtime::RecompiledFunction gThreadCreatePrev = nullptr;
    void threadCreateProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t entry = GPR_U32(ctx, 4);
        const uint32_t prio = GPR_U32(ctx, 7);
        const uint32_t namePtr = GPR_U32(ctx, 10);
        const uint32_t ra = GPR_U32(ctx, 31);
        if (gThreadCreatePrev != nullptr)
            gThreadCreatePrev(rdram, ctx, runtime);
        const uint32_t block = GPR_U32(ctx, 2);
        static uint32_t sCalls = 0u;
        if (sCalls < 60u)
        {
            ++sCalls;
            std::fprintf(stderr, "[create] entry=0x%08X prio=%u name=0x%08X ra=0x%08X -> block=0x%08X\n",
                         entry, prio, namePtr, ra, block);
        }
    }

    PS2Runtime::RecompiledFunction gJobPostPrev = nullptr;
    void jobPostProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t fn = GPR_U32(ctx, 4);
        const uint32_t ra = GPR_U32(ctx, 31);
        static uint32_t sCalls = 0u;
        if (sCalls < 40u)
        {
            ++sCalls;
            std::fprintf(stderr, "[post] enter fn=0x%08X ra=0x%08X\n", fn, ra);
        }
        if (gJobPostPrev != nullptr)
            gJobPostPrev(rdram, ctx, runtime);
        if (sCalls <= 40u && sCalls > 0u)
            std::fprintf(stderr, "[post] leave ret=%u count=%u\n",
                         static_cast<unsigned>(GPR_U32(ctx, 2)),
                         static_cast<unsigned>(runtime->Load32(rdram, ctx, 0x003DB1F4u)));
    }

    PS2Runtime::RecompiledFunction gAppStartPrev = nullptr;
    void appStartProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = GPR_U32(ctx, 31);
        static uint32_t sCalls = 0u;
        if (sCalls < 10u)
        {
            ++sCalls;
            std::fprintf(stderr, "[appstart] enter ra=0x%08X\n", ra);
        }
        if (gAppStartPrev != nullptr)
            gAppStartPrev(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction gJobStepPrev = nullptr;
    void jobStepProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 20u)
            std::fprintf(stderr, "[jobstep] enter #%u pc=0x%08X ra=0x%08X a0=0x%08X\n", sCalls,
                         static_cast<unsigned>(ctx->pc), GPR_U32(ctx, 31), GPR_U32(ctx, 4));
        if (gJobStepPrev != nullptr)
            gJobStepPrev(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction gJobCfgPrev = nullptr;
    void jobCfgProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 20u)
            std::fprintf(stderr, "[jobcfg] enter #%u ra=0x%08X a0=0x%08X\n", sCalls, GPR_U32(ctx, 31), GPR_U32(ctx, 4));
        if (gJobCfgPrev != nullptr)
            gJobCfgPrev(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction gStepWrapPrev = nullptr;
    void stepWrapProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 12u)
        {
            const uint32_t param = GPR_U32(ctx, 4);
            uint32_t obj = 0u, vt = 0u, m8 = 0u, mC = 0u;
            if (param >= 0x00100000u && param < 0x02000000u)
                obj = runtime->Load32(rdram, ctx, param);
            if (obj >= 0x00100000u && obj < 0x02000000u)
            {
                vt = runtime->Load32(rdram, ctx, obj + 0x10u);
                if (vt >= 0x00100000u && vt < 0x02000000u)
                {
                    m8 = runtime->Load32(rdram, ctx, vt + 0x08u);
                    mC = runtime->Load32(rdram, ctx, vt + 0x0Cu);
                }
            }
            std::fprintf(stderr, "[stepwrap] #%u param=0x%08X obj=0x%08X vt=0x%08X m8=0x%08X mC=0x%08X ra=0x%08X\n",
                         sCalls, param, obj, vt, m8, mC, GPR_U32(ctx, 31));
        }
        if (gStepWrapPrev != nullptr)
            gStepWrapPrev(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction gResumePrev = nullptr;
    void resumeProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 12u)
        {
            // FUN_00152200 reads the current block from its per-priority table; the block base for slot 2 is
            // 0x407580, so sample the trio directly.
            const uint32_t b0 = runtime->Load32(rdram, ctx, 0x00407730u);
            const uint32_t b4 = runtime->Load32(rdram, ctx, 0x00407734u);
            const uint32_t b8 = runtime->Load32(rdram, ctx, 0x00407738u);
            const uint32_t f3 = runtime->Load8(rdram, ctx, 0x00407773u);
            std::fprintf(stderr, "[resume] #%u ra=0x%08X slot2 +1B0=0x%08X +1B4=0x%08X +1B8=0x%08X +1F3=%u\n",
                         sCalls, GPR_U32(ctx, 31), b0, b4, b8, static_cast<unsigned>(f3));
        }
        if (gResumePrev != nullptr)
            gResumePrev(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction gThunkPrev = nullptr;
    void thunkProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 12u)
        {
            const uint32_t a0 = GPR_U32(ctx, 4);
            const uint32_t obj = (a0 >= 0x00100000u && a0 < 0x02000000u) ? runtime->Load32(rdram, ctx, a0) : 0u;
            const uint32_t vt = (obj >= 0x00100000u && obj < 0x02000000u) ? runtime->Load32(rdram, ctx, obj + 0x10u) : 0u;
            const uint32_t mC = (vt >= 0x00100000u && vt < 0x02000000u) ? runtime->Load32(rdram, ctx, vt + 0x0Cu) : 0u;
            std::fprintf(stderr, "[thunk] #%u a0=0x%08X obj=0x%08X vt=0x%08X target=0x%08X ra=0x%08X\n",
                         sCalls, a0, obj, vt, mC, GPR_U32(ctx, 31));
        }
        if (gThunkPrev != nullptr)
            gThunkPrev(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction gReaderAvailPrev = nullptr;
    PS2Runtime::RecompiledFunction gReaderCmdPrev = nullptr;
    void loaderPollProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t job = GPR_U32(ctx, 4);
        uint32_t key = 0u;
        uint32_t jobWords[6] = {};
        if (job >= 0x00100000u && job < 0x02000000u)
        {
            key = runtime->Load32(rdram, ctx, job);
            for (uint32_t i = 0u; i < 6u; ++i)
                jobWords[i] = runtime->Load32(rdram, ctx, job + i * 4u);
        }
        if (gLoaderPollPrev != nullptr)
            gLoaderPollPrev(rdram, ctx, runtime);
        const uint32_t ret = GPR_U32(ctx, 2);
        const uint32_t callerRa = GPR_U32(ctx, 31);
        static uint32_t sCalls = 0u;
        static uint32_t sLastJob = 0xFFFFFFFFu, sLastRet = 0xFFFFFFFFu, sLastRa = 0xFFFFFFFFu;
        ++sCalls;
        if (job != sLastJob || ret != sLastRet || callerRa != sLastRa || sCalls <= 50u)
        {
            sLastJob = job;
            sLastRet = ret;
            sLastRa = callerRa;
            std::fprintf(stderr, "[poll] #%u job=0x%08X busy=%u ra=0x%08X\n", sCalls, job, ret, callerRa);
            if (job >= 0x00100000u && job < 0x02000000u)
            {
                std::fprintf(stderr, "[poll]   job words: %08X %08X %08X %08X %08X %08X (key=0x%08X)\n",
                             jobWords[0], jobWords[1], jobWords[2], jobWords[3], jobWords[4], jobWords[5], key);
                std::fprintf(stderr, "[poll]   blocks with +0x200 == key:");
                bool any = false;
                for (uint32_t i = 0u; i < 64u; ++i)
                {
                    const uint32_t b = 0x00407160u + i * 0x210u;
                    if (runtime->Load32(rdram, ctx, b + 0x200u) != key)
                        continue;
                    any = true;
                    char name[24] = {};
                    for (uint32_t c = 0u; c < sizeof(name) - 1u; ++c)
                    {
                        const uint8_t ch = runtime->Load8(rdram, ctx, b + 0x1D0u + c);
                        if (ch == 0u)
                            break;
                        name[c] = static_cast<char>(ch);
                    }
                    std::fprintf(stderr, " [%u]%s state=%u prio=%u", i, name,
                                 static_cast<unsigned>(runtime->Load8(rdram, ctx, b + 0x1F0u)),
                                 static_cast<unsigned>(runtime->Load8(rdram, ctx, b + 0x1F1u)));
                }
                if (!any)
                    std::fprintf(stderr, " (none)");
                std::fprintf(stderr, "  ret=0x%08X\n", ret);
            }
        }
        else if ((sCalls % 200u) == 0u)
        {
            const uint32_t slot2 = 0x00407160u + 2u * 0x210u;
            std::fprintf(stderr, "[poll] #%u repeat job=0x%08X busy=%u ra=0x%08X slot2active=%u\n", sCalls, job, ret,
                         callerRa, static_cast<unsigned>(runtime->Load8(rdram, ctx, slot2 + 0x1F0u)));
        }
    }

    void scriptReaderAvailProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t h = GPR_U32(ctx, 4);
        if (gReaderAvailPrev != nullptr)
            gReaderAvailPrev(rdram, ctx, runtime);
        static uint32_t sCalls = 0u;
        ++sCalls;
        const uint32_t ret = GPR_U32(ctx, 2);
        if (ret != 0u || sCalls <= 20u || (sCalls % 500u) == 0u)
            std::fprintf(stderr, "[reader-avail] #%u h=0x%08X ret=0x%08X\n", sCalls, h, ret);
    }

    void scriptReaderCmdProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t h = GPR_U32(ctx, 4);
        if (gReaderCmdPrev != nullptr)
            gReaderCmdPrev(rdram, ctx, runtime);
        static uint32_t sCalls = 0u;
        ++sCalls;
        const uint32_t ret = GPR_U32(ctx, 2);
        if (sCalls <= 40u || (sCalls % 500u) == 0u)
            std::fprintf(stderr, "[reader-cmd] #%u h=0x%08X id=0x%X\n", sCalls, h, ret);
    }
    PS2Runtime::RecompiledFunction gEnginePrev = nullptr;
    PS2Runtime::RecompiledFunction gFreePrev = nullptr;
    PS2Runtime::RecompiledFunction gAllocPrev = nullptr;
    PS2Runtime::RecompiledFunction gFree2Prev = nullptr;
    PS2Runtime::RecompiledFunction gDtorPrev = nullptr;
    PS2Runtime::RecompiledFunction gDtor2Prev = nullptr;
    void engineDtor2Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        std::fprintf(stderr, "[enginedtor2] obj=0x%08X flag=0x%08X ra=0x%08X\n", GPR_U32(ctx, 4), GPR_U32(ctx, 5),
                     GPR_U32(ctx, 31));
        if (gDtor2Prev != nullptr)
            gDtor2Prev(rdram, ctx, runtime);
    }
    void engineDtorProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        std::fprintf(stderr, "[enginedtor] obj=0x%08X flag=0x%08X ra=0x%08X\n", GPR_U32(ctx, 4), GPR_U32(ctx, 5),
                     GPR_U32(ctx, 31));
        if (gDtorPrev != nullptr)
            gDtorPrev(rdram, ctx, runtime);
    }
    void heapFree2Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t arg = GPR_U32(ctx, 4);
        const uint32_t arg2 = GPR_U32(ctx, 5);
        if ((arg >= 0x004E9000u && arg <= 0x004EA800u) || (arg2 >= 0x004E9000u && arg2 <= 0x004EA800u))
        {
            std::fprintf(stderr, "[heapfree2] tid=%d a0=0x%08X a1=0x%08X ra=0x%08X\n", runtime->eeScheduler().currentThreadId(), arg, arg2, GPR_U32(ctx, 31));
            // Diagnostic: PCSX2 never frees this block. Refusing the free shows whether the delete is
            // the gate that stops the boot.
            if (std::getenv("TOL_REFUSE_ENGINE_FREE") != nullptr && arg == 0x004E9D70u)
            {
                static uint32_t sBlocked = 0u;
                if (sBlocked < 8u)
                {
                    ++sBlocked;
                    std::fprintf(stderr, "[refuse-free] blocked free(0x4E9D70) #%u ra=0x%08X\n", sBlocked,
                                 GPR_U32(ctx, 31));
                }
                return;
            }
            // Guest stack scan: $ra is unreliable (two table entries cover the same instructions), so
            // look for values on the stack that are real dispatch targets - those are return addresses.
            const uint32_t sp = GPR_U32(ctx, 29);
            std::fprintf(stderr, "[stackscan] sp=0x%08X\n", sp);
            for (int32_t off = -0x600; off < 0x140; off += 4)
            {
                const uint32_t v = runtime->Load32(rdram, ctx, sp + static_cast<uint32_t>(off));
                if (v >= 0x00100000u && v < 0x003D1CBCu && runtime->hasFunction(v))
                    std::fprintf(stderr, "[stackscan] sp%+d = 0x%08X\n", off, v);
            }
            std::fprintf(stderr, "[stackscan] raw sp-0x60..sp+0x30:");
            for (int32_t off = -0x60; off < 0x30; off += 4)
                std::fprintf(stderr, " %+d:%08X", off, runtime->Load32(rdram, ctx, sp + static_cast<uint32_t>(off)));
            std::fprintf(stderr, "\n");
        }
        if (gFree2Prev != nullptr)
            gFree2Prev(rdram, ctx, runtime);
    }

    void heapAllocProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t size = GPR_U32(ctx, 4);
        const uint32_t ra = GPR_U32(ctx, 31);
        // Walk the allocator's free list just before the renderer's first 0x154 buffer request.
        if (size == 0x154u && std::getenv("TOL_DUMP_FREELIST") != nullptr)
        {
            static bool sDumped = false;
            if (!sDumped)
            {
                sDumped = true;
                const uint32_t root = runtime->Load32(rdram, ctx, 0x003DAF84u);
                const uint32_t head = runtime->Load32(rdram, ctx, root + 8u);
                std::fprintf(stderr, "[freelist] root=0x%08X head=0x%08X\n", root, head);
                uint32_t node = head;
                uint32_t guard = 0u;
                for (uint32_t n = 0u; n < 64u && node >= 0x00100000u && node < 0x02000000u; ++n)
                {
                    const uint32_t magic = runtime->Load32(rdram, ctx, node);
                    const uint32_t nodeSize = runtime->Load32(rdram, ctx, node + 0x10u);
                    const uint32_t prev = runtime->Load32(rdram, ctx, node + 0x14u);
                    const uint32_t next = runtime->Load32(rdram, ctx, node + 0x18u);
                    std::fprintf(stderr, "[freelist] node=0x%08X magic=0x%08X size=0x%X prev=0x%08X next=0x%08X\n",
                                 node, magic, nodeSize, prev, next);
                    if (next == guard || next == node)
                        break;
                    guard = node;
                    node = next;
                }
            }
        }
        if (gAllocPrev != nullptr)
            gAllocPrev(rdram, ctx, runtime);
        const uint32_t ret = GPR_U32(ctx, 2);
        if (std::getenv("TOL_TRACE_ALLOC") != nullptr)
        {
            static uint32_t sLogged = 0u;
            if (sLogged < 400u)
            {
                ++sLogged;
                std::fprintf(stderr, "[alloc] #%u size=0x%X ret=0x%08X ra=0x%08X\n", sLogged, size, ret, ra);
            }
        }
        if (ret >= 0x004E9D00u && ret <= 0x004EA400u)
            std::fprintf(stderr, "[heapalloc] size=0x%X ret=0x%08X ra=0x%08X\n", size, ret, ra);
    }

    // The engine object at 0x4E9D70 is released while the global at 0x3DB320 still points at it.
    // FUN_001008d0 is the underlying free; logging frees whose argument lands in its neighbourhood
    // names the caller that releases it.
    void heapFreeProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t arg = GPR_U32(ctx, 4);
        const uint32_t ra = GPR_U32(ctx, 31);
        if (arg >= 0x004E9000u && arg <= 0x004EA800u)
            std::fprintf(stderr, "[heapfree] ptr=0x%08X ra=0x%08X caller's ra=0x%08X\n", arg, ra,
                         runtime->eeScheduler().currentThreadId());
        if (gFreePrev != nullptr)
            gFreePrev(rdram, ctx, runtime);
    }
    PS2Runtime::RecompiledFunction gEngineObjPrev = nullptr;

    // FUN_001ED0C0 returns the engine object; FUN_001EE060 calls vtable slot 0x1C on it to step the
    // script. Naming the object and its step entry says whether the engine is being advanced at all.
    void scriptEngineObjProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gEngineObjPrev != nullptr)
            gEngineObjPrev(rdram, ctx, runtime);
        const uint32_t obj = GPR_U32(ctx, 2);
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 8u || (sCalls % 500u) == 0u)
        {
            uint32_t vtable = 0u, step = 0u, f0 = 0u, f1 = 0u, f2 = 0u, f3 = 0u;
            if (obj >= 0x00100000u && obj < 0x02000000u)
            {
                vtable = runtime->Load32(rdram, ctx, obj);
                f0 = runtime->Load32(rdram, ctx, obj + 4u);
                f1 = runtime->Load32(rdram, ctx, obj + 8u);
                f2 = runtime->Load32(rdram, ctx, obj + 12u);
                f3 = runtime->Load32(rdram, ctx, obj + 16u);
                if (vtable >= 0x00100000u && vtable < 0x02000000u)
                    step = runtime->Load32(rdram, ctx, vtable + 0x1Cu);
            }
            std::fprintf(stderr, "[engineobj] #%u obj=0x%08X vt=0x%08X step=0x%08X fields=%08X %08X %08X %08X\n",
                         sCalls, obj, vtable, step, f0, f1, f2, f3);
        }
    }

    // FUN_001EE060 is the script engine's per-iteration entry. Its two globals gate the engine, and
    // FUN_001ED0C0 returns the object whose vtable slot 0x1C is called to step it, so logging them says
    // whether the engine is advancing or parked.
    void scriptEngineProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gEnginePrev != nullptr)
            gEnginePrev(rdram, ctx, runtime);
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (std::getenv("TOL_DUMP_LOADER") != nullptr && sCalls >= 2u && sCalls <= 4u)
        {
            std::fprintf(stderr, "[tasks] #%u active tasks at 0x407160:", sCalls);
            for (uint32_t i = 0u; i < 64u; ++i)
            {
                const uint32_t b = 0x00407160u + i * 0x210u;
                const uint8_t busy = static_cast<uint8_t>(runtime->Load8(rdram, ctx, b + 0x1F0u));
                if (busy == 0u)
                    continue;
                const uint32_t prio = runtime->Load8(rdram, ctx, b + 0x1F1u);
                const uint32_t namePtr = b + 0x1D0u;
                char name[24] = {};
                for (uint32_t c = 0u; c < sizeof(name) - 1u; ++c)
                {
                    const uint8_t ch = runtime->Load8(rdram, ctx, namePtr + c);
                    if (ch == 0u)
                        break;
                    name[c] = static_cast<char>(ch);
                }
                std::fprintf(stderr, " [%u]=%s(p%u)", i, name, prio);
            }
            std::fprintf(stderr, "\n");
        }
        if (const char *dumpPath = std::getenv("TOL_DUMP_ENGINE"))
        {
            static bool sDumped = false;
            if (!sDumped && sCalls >= 1u)
            {
                sDumped = true;
                if (std::FILE *fp = std::fopen(dumpPath, "wb"))
                {
                    for (uint32_t i = 0u; i < 0x400u; ++i)
                    {
                        const uint8_t byte = runtime->Load8(rdram, ctx, 0x004E9D40u + i);
                        std::fwrite(&byte, 1u, 1u, fp);
                    }
                    std::fclose(fp);
                    std::fprintf(stderr, "[engine] dumped 0x4E9D40..0x4EA140 -> %s\n", dumpPath);
                }
            }
        }
        if (const char *scriptPath = std::getenv("TOL_DUMP_SCRIPT"))
        {
            static bool sScriptDumped = false;
            if (!sScriptDumped)
            {
                sScriptDumped = true;
                if (std::FILE *sf = std::fopen(scriptPath, "wb"))
                {
                    for (uint32_t i = 0u; i < 0x20000u; ++i)
                    {
                        const uint8_t byte = runtime->Load8(rdram, ctx, 0x01523010u + i);
                        std::fwrite(&byte, 1u, 1u, sf);
                    }
                    std::fclose(sf);
                    std::fprintf(stderr, "[engine] dumped script 0x1523010..0x1543010 -> %s\n", scriptPath);
                }
            }
        }
        if (sCalls <= 40u || (sCalls % 200u) == 0u)
        {
            const uint32_t g334 = runtime->Load32(rdram, ctx, 0x003DB334u);
            const uint32_t g328 = runtime->Load32(rdram, ctx, 0x003DB328u);
            const uint32_t sub = runtime->Load32(rdram, ctx, 0x003DB320u);
            uint32_t sub08 = 0u, sub0c = 0u, sub10 = 0u;
            uint8_t sub14 = 0u;
            if (sub >= 0x00100000u && sub < 0x02000000u)
            {
                const uint32_t renderer = runtime->Load32(rdram, ctx, sub + 0x0Cu);
                if (renderer >= 0x00100000u && renderer < 0x02000000u)
                {
                    sub08 = runtime->Load32(rdram, ctx, renderer + 0x08u);
                    sub0c = runtime->Load32(rdram, ctx, renderer + 0x0Cu);
                    sub10 = runtime->Load32(rdram, ctx, renderer + 0x10u);
                    sub14 = runtime->Load8(rdram, ctx, renderer + 0x14u);
                    const uint32_t h18 = runtime->Load32(rdram, ctx, renderer + 0x18u);
                    const uint32_t h1c = runtime->Load32(rdram, ctx, renderer + 0x1Cu);
                    const uint32_t h24 = runtime->Load32(rdram, ctx, renderer + 0x24u);
                    const uint32_t pend = runtime->Load32(rdram, ctx, renderer + 0x28u);
                    const uint32_t cnt34 = runtime->Load32(rdram, ctx, renderer + 0x34u);
                    const uint32_t mode = runtime->Load32(rdram, ctx, renderer + 0x158u);
                    const uint32_t st160 = runtime->Load32(rdram, ctx, renderer + 0x160u);
                    std::fprintf(stderr,
                                 "[engine] #%u script h18=0x%08X h1C=0x%08X reader=0x%08X pending=%u cnt34=%u "
                                 "mode=%u st160=%u\n",
                                 sCalls, h18, h1c, h24, pend, cnt34, mode, st160);
                    for (uint32_t k = 0u; k < 3u; ++k)
                    {
                        const uint32_t off = (k == 2u) ? 0x18u : (0x0Cu + k * 4u);
                        const uint32_t obj = runtime->Load32(rdram, ctx, sub + off);
                        uint32_t vt = 0u, step = 0u;
                        if (obj >= 0x00100000u && obj < 0x02000000u)
                        {
                            vt = runtime->Load32(rdram, ctx, obj);
                            if (vt >= 0x00100000u && vt < 0x02000000u)
                                step = runtime->Load32(rdram, ctx, vt + 0x1Cu);
                        }
                        std::fprintf(stderr, "[engine] #%u substep%u obj=0x%08X vt=0x%08X step1C=0x%08X\n",
                                     sCalls, k, obj, vt, step);
                    }
                    if (std::getenv("TOL_DUMP_LOADER") != nullptr && sCalls >= 2u && sCalls <= 4u)
                    {
                        std::fprintf(stderr, "[loader] globals 0x3DB1E0:");
                        for (uint32_t w = 0u; w < 16u; ++w)
                            std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, 0x003DB1E0u + w * 4u));
                        std::fprintf(stderr, "\n[loader] table 0x497010:");
                        for (uint32_t w = 0u; w < 16u; ++w)
                            std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, 0x00497010u + w * 4u));
                        std::fprintf(stderr, "\n");
                    }
                }
            }
            std::fprintf(stderr, "[engine] #%u g334=0x%08X g328=0x%08X renderer +8=%08X +C=%08X +10=%08X +14=%u\n",
                         sCalls, g334, g328, sub08, sub0c, sub10, static_cast<unsigned>(sub14));
        }
    }

    // FUN_00152160 scans the 64 objects at 0x407160 (stride 0x210) for one whose byte +0x1F0 is set and
    // whose +0x200 equals its argument; FUN_001521c0 turns that into "the load task is still busy", which
    // is the condition FUN_00164F80's loader loop spins on. Naming the object says which subsystem the
    // boot is waiting for.
    void scriptTaskFindProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t arg = GPR_U32(ctx, 4);
        const uint32_t callerRa = GPR_U32(ctx, 31);
        if (gTaskFindPrev != nullptr)
            gTaskFindPrev(rdram, ctx, runtime);
        const uint32_t ret = GPR_U32(ctx, 2);
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (std::getenv("TOL_FORCE_TASK_IDLE") != nullptr && arg == 0x00407790u)
        {
            static uint32_t sForced = 0u;
            if (sForced < 3u)
            {
                ++sForced;
                std::fprintf(stderr, "[taskfind] forcing daemon block idle (call #%u)\n", sCalls);
            }
            SET_GPR_U32(ctx, 2, 0u);
            return;
        }
        if (sCalls <= 20u || (sCalls % 2000u) == 0u)
        {
            std::fprintf(stderr, "[taskfind] #%u arg=0x%08X ret=0x%08X ra=0x%08X", sCalls, arg, ret, callerRa);
            if (ret >= 0x00407000u && ret < 0x00410000u)
                std::fprintf(stderr, " slot=%u busy=%u id=0x%08X", (ret - 0x00407160u) / 0x210u,
                             runtime->Load8(rdram, ctx, ret + 0x1F0u), runtime->Load32(rdram, ctx, ret + 0x200u));
            std::fprintf(stderr, "\n");
        }
        if (sCalls == 12u)
        {
            std::fprintf(stderr, "[taskfind] script handle 0x015230A0:");
            for (uint32_t off = 0u; off < 0x20u; off += 4u)
                std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, 0x015230A0u + off));
            std::fprintf(stderr, "\n");
            for (uint32_t slot = 2u; slot <= 3u; ++slot)
            {
                const uint32_t base = 0x00407160u + slot * 0x210u;
                std::fprintf(stderr, "[taskfind] --- slot %u @0x%08X ---\n", slot, base);
                for (uint32_t off = 0u; off < 0x40u; off += 16u)
                {
                    uint32_t w0 = runtime->Load32(rdram, ctx, base + off);
                    uint32_t w1 = runtime->Load32(rdram, ctx, base + off + 4u);
                    uint32_t w2 = runtime->Load32(rdram, ctx, base + off + 8u);
                    uint32_t w3 = runtime->Load32(rdram, ctx, base + off + 12u);
                    std::fprintf(stderr, "[taskfind]   +0x%02X: %08X %08X %08X %08X\n", off, w0, w1, w2, w3);
                }
                for (uint32_t off = 0x1B0u; off < 0x210u; off += 16u)
                {
                    uint32_t w0 = runtime->Load32(rdram, ctx, base + off);
                    uint32_t w1 = runtime->Load32(rdram, ctx, base + off + 4u);
                    uint32_t w2 = runtime->Load32(rdram, ctx, base + off + 8u);
                    uint32_t w3 = runtime->Load32(rdram, ctx, base + off + 12u);
                    std::fprintf(stderr, "[taskfind]   +0x%02X: %08X %08X %08X %08X\n", off, w0, w1, w2, w3);
                }
            }
        }
    }

    void scriptLoaderEntryProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)    {
        static uint32_t sCalls = 0u;
        const int tid = runtime->eeScheduler().currentThreadId();
        if (gLoaderEntryPrev != nullptr)
            gLoaderEntryPrev(rdram, ctx, runtime);
        ++sCalls;
        if (sCalls <= 8u || (sCalls % 256u) == 0u)
            std::fprintf(stderr, "[script] loader-entry #%u tid=%d\n", sCalls, tid);
    }

    void scriptLoaderStartProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const int tid = runtime->eeScheduler().currentThreadId();
        if (gLoaderStartPrev != nullptr)
            gLoaderStartPrev(rdram, ctx, runtime);
        ++sCalls;
        if (sCalls <= 8u || (sCalls % 256u) == 0u)
            std::fprintf(stderr, "[script] loader-start #%u tid=%d\n", sCalls, tid);
    }

    // The AppCell loader row entry_00164f8c is dispatched at several interior switch cases when the microkernel
    // resumes it after a yield. Wrap the four decision points so "where did the daemon resume" is measured
    // instead of inferred: row start, after the task call, the poll, and the no-task path.
    struct LoaderSpot
    {
        uint32_t pc = 0u;
        PS2Runtime::RecompiledFunction prev = nullptr;
        const char *name = "";
        uint32_t hits = 0u;
    };
    LoaderSpot gLoaderSpots[] = {
        {0x00164F8Cu, nullptr, "row-start"},
        {0x00164FA4u, nullptr, "after-task"},
        {0x00164FCCu, nullptr, "poll"},
        {0x001650A8u, nullptr, "no-task"},
    };

    void loaderSpotProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        for (auto &spot : gLoaderSpots)
        {
            if (spot.pc != ctx->pc)
                continue;
            ++spot.hits;
            if (spot.hits <= 12u || (spot.hits % 500u) == 0u)
                std::fprintf(stderr, "[loaderspot] %s #%u tid=%d ra=0x%08X v0=0x%08X s0=0x%08X sp=0x%08X\n",
                             spot.name, spot.hits, runtime->eeScheduler().currentThreadId(), GPR_U32(ctx, 31),
                             GPR_U32(ctx, 2), GPR_U32(ctx, 16), GPR_U32(ctx, 29));
            if (spot.prev != nullptr)
                spot.prev(rdram, ctx, runtime);
            return;
        }
        std::fprintf(stderr, "[loaderspot] unexpected pc=0x%08X\n", ctx->pc);
    }

    // FUN_0016AD0's per-frame body ends with FUN_001516B0 right after the priority pumps, so its call rate is
    // the frame-loop rate. One line per 10 calls answers "is it looping slowly or not looping at all".
    PS2Runtime::RecompiledFunction gFrameBodyPrev = nullptr;
    void frameBodyProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        static std::chrono::steady_clock::time_point sStart = std::chrono::steady_clock::now();
        ++sCalls;
        if ((sCalls % 10u) == 1u)
        {
            const double dt =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - sStart).count();
            std::fprintf(stderr, "[framebody] #%u t=%.1fs rate=%.2f/s ra=0x%08X\n", sCalls, dt,
                         dt > 0.0 ? static_cast<double>(sCalls) / dt : 0.0, GPR_U32(ctx, 31));
        }
        if (gFrameBodyPrev != nullptr)
            gFrameBodyPrev(rdram, ctx, runtime);
    }

    void installScriptThreadProbes(PS2Runtime &runtime)
    {
        if (!scriptTraceEnabled())
            return;
        const struct
        {
            uint32_t pc;
            PS2Runtime::RecompiledFunction probe;
            PS2Runtime::RecompiledFunction *prev;
            const char *name;
        } table[] = {
            {0x00152160u, &scriptTaskFindProbe, &gTaskFindPrev, "taskfind"},
            {0x00165420u, &loaderPollProbe, &gLoaderPollPrev, "poll"},
            {0x00151FF0u, &loopRunProbe, &gLoopRunPrev, "loop-ff0"},
            {0x00151CF0u, &taskRunProbe, &gTaskRunPrev, "task-run"},
            {0x001518C0u, &threadCreateProbe, &gThreadCreatePrev, "thread-create"},
            {0x00165150u, &jobPostProbe, &gJobPostPrev, "job-post"},
            {0x002055B0u, &appStartProbe, &gAppStartPrev, "app-start"},
            {0x00204690u, &jobStepProbe, &gJobStepPrev, "job-step"},
            {0x00204630u, &jobCfgProbe, &gJobCfgPrev, "job-cfg"},
            // {0x00165220u, &stepWrapProbe, &gStepWrapPrev, "step-wrap"},  // disabled: probe would occupy the 0x165220 slot
            {0x00152200u, &resumeProbe, &gResumePrev, "resume"},
            {0x00165400u, &thunkProbe, &gThunkPrev, "thunk"},            {0x0016E3B0u, &loopE3b0Probe, &gLoopE3b0Prev, "loop-e3b0"},
            {0x0016D230u, &loopD230Probe, &gLoopD230Prev, "loop-d230"},
            {0x001F88F0u, &scriptReaderAvailProbe, &gReaderAvailPrev, "reader-avail"},
            {0x001F8920u, &scriptReaderCmdProbe, &gReaderCmdPrev, "reader-cmd"},
            {0x001EE060u, &scriptEngineProbe, &gEnginePrev, "engine"},
            {0x001ED0C0u, &scriptEngineObjProbe, &gEngineObjPrev, "engineobj"},
            {0x001013C0u, &heapFreeProbe, &gFreePrev, "heapfree"},
            {0x00101420u, &heapAllocProbe, &gAllocPrev, "heapalloc"},
            {0x00101440u, &heapFree2Probe, &gFree2Prev, "heapfree2"},
            {0x00231E20u, &engineDtorProbe, &gDtorPrev, "enginedtor"},
            {0x00231ED0u, &engineDtor2Probe, &gDtor2Prev, "enginedtor2"},
            {0x001ECBE0u, &scriptDispatchProbe, &gDispatchPrev, "dispatch"},
            {0x001EDF80u, &scriptSlotLoopProbe, &gSlotLoopPrev, "slot-loop"},
            {0x00164F80u, &scriptLoaderEntryProbe, &gLoaderEntryPrev, "loader-entry"},
            {0x00164EA0u, &scriptLoaderStartProbe, &gLoaderStartPrev, "loader-start"},
        };
        for (const auto &entry : table)
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(entry.pc);
            if (fn == nullptr)
            {
                std::fprintf(stderr, "[script] 0x%08X (%s) not in function table\n", entry.pc, entry.name);
                continue;
            }
            *entry.prev = fn;
            runtime.replaceFunction(entry.pc, entry.probe);
        }
        std::fprintf(stderr, "[script] thread probes installed (dispatch/slot-loop/loader)\n");

        for (auto &spot : gLoaderSpots)
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(spot.pc);
            if (fn == nullptr)
            {
                std::fprintf(stderr, "[script] loader spot 0x%08X (%s) not in function table\n", spot.pc, spot.name);
                continue;
            }
            spot.prev = fn;
            runtime.replaceFunction(spot.pc, &loaderSpotProbe);
        }

        PS2Runtime::RecompiledFunction frameBodyFn = runtime.lookupFunction(0x001516B0u);
        if (frameBodyFn != nullptr)
        {
            gFrameBodyPrev = frameBodyFn;
            runtime.replaceFunction(0x001516B0u, &frameBodyProbe);
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // PUMP HEALTH PROBE (TOL_TRACE_DVCI=1) - diagnostic.
    //
    // The extent-table loop is `while (FUN_00196460(i) != 3) FUN_0019A080();`. FUN_0019A080 -> FUN_001B7688(5)
    // dispatches slot 5; FUN_00198280 (inside the full pump FUN_00198230) calls FUN_00197940, the DVCI/ADXF pump,
    // which ends with the credit tick FUN_001973A8 (the only thing that can raise the handle to state 3).
    // FUN_00197940 early-returns while DAT_00393208 != 0, so sampling that guard *outside* the pump tells us
    // whether the pump is actually running or wedged.
    constexpr uint32_t kAdxfPumpPc = 0x00197940u;
    constexpr uint32_t kIoWaitPc = 0x0019A080u;
    constexpr uint32_t kDvciHandle = 0x00390738u;
    constexpr uint32_t kSlot5Table = 0x0049C790u;
    PS2Runtime::RecompiledFunction gAdxfPumpOriginal = nullptr;
    PS2Runtime::RecompiledFunction gIoWaitOriginal = nullptr;
    uint32_t gPumpCalls = 0u;
    uint32_t gPumpBlocked = 0u;

    void adxfPumpProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t guard = runtime->Load32(rdram, ctx, 0x00393208u);
        ++gPumpCalls;
        if (guard != 0u)
            ++gPumpBlocked;
        if (gPumpCalls <= 10u || (gPumpCalls % 500u) == 0u)
        {
            std::fprintf(stderr, "[adxf-pump] #%u guard=%u blocked=%u\n", gPumpCalls, guard, gPumpBlocked);
        }
        if (gAdxfPumpOriginal != nullptr)
            gAdxfPumpOriginal(rdram, ctx, runtime);

        // A completed pump walks the guard 1..6 and clears it. Anything else means the pump left the
        // state machine mid-sequence - either a checkpoint bail (the recompiled body returns and the
        // scheduler resumes at ctx->pc later) or a dropped invocation - and every later call then
        // early-returns at `if (DAT_00393208 != 0)`. Log the transitions, not every call.
        const uint32_t after = runtime->Load32(rdram, ctx, 0x00393208u);
        if (gPumpCalls == 60u || gPumpCalls == 2000u)
        {
            if (const char *dumpPath = std::getenv("TOL_DUMP_VRAM"))
            {
                char scriptPath[512];
                std::snprintf(scriptPath, sizeof(scriptPath), "%s_script.bin", dumpPath);
                if (std::FILE *sf = std::fopen(scriptPath, "wb"))
                {
                    for (uint32_t i = 0u; i < 0x81000u; ++i)
                    {
                        const uint8_t byte = runtime->Load8(rdram, ctx, 0x01520000u + i);
                        std::fwrite(&byte, 1u, 1u, sf);
                    }
                    std::fclose(sf);
                    std::fprintf(stderr, "[adxf] script window dumped -> %s\n", scriptPath);
                }
                char destPath[512];
                std::snprintf(destPath, sizeof(destPath), "%s_dest.bin", dumpPath);
                if (std::FILE *df = std::fopen(destPath, "wb"))
                {
                    for (uint32_t i = 0u; i < 0x1000u; ++i)
                    {
                        const uint8_t byte = runtime->Load8(rdram, ctx, 0x005C64C0u + i);
                        std::fwrite(&byte, 1u, 1u, df);
                    }
                    std::fclose(df);
                    std::fprintf(stderr, "[adxf] load dest dumped -> %s\n", destPath);
                }
            }
        }
        static uint32_t sLastAfter = 0u;
        static uint32_t sLeaks = 0u;
        if (after != sLastAfter)
        {
            if (sLeaks < 40u)
            {
                std::fprintf(stderr, "[adxf-guard] #%u before=%u after=%u pc=0x%08X ra=0x%08X sp=0x%08X\n",
                             gPumpCalls, guard, after, ctx->pc, GPR_U32(ctx, 31), GPR_U32(ctx, 29));
                ++sLeaks;
            }
            sLastAfter = after;
        }
    }

    void ioWaitProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sCalls <= 10u || (sCalls % 10u) == 0u)
        {
            std::fprintf(stderr, "[io-wait] #%u guard=%u gate=%08X slot5:", sCalls,
                         runtime->Load32(rdram, ctx, 0x00393208u), runtime->Load32(rdram, ctx, 0x0039E838u));
            for (int i = 0; i < 6; ++i)
                std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, kSlot5Table + static_cast<uint32_t>(i) * 8u));
            std::fprintf(stderr, " | h1=%u hC=%u h14=%u | s1=%u s58=%u\n",
                         runtime->Load8(rdram, ctx, kDvciHandle + 1u),
                         runtime->Load32(rdram, ctx, kDvciHandle + 0xCu),
                         runtime->Load32(rdram, ctx, kDvciHandle + 0x14u),
                         runtime->Load8(rdram, ctx, kMapAfsStream + 1u),
                         runtime->Load32(rdram, ctx, kMapAfsStream + 0x58u));
        }
        if (sCalls == 60u)
        {
            std::fprintf(stderr, "[adxf-slots] all streams at wait #%u:\n", sCalls);
            for (int i = 0; i < 40; ++i)
            {
                const uint32_t s = 0x0039E848u + static_cast<uint32_t>(i) * 0x60u;
                const uint32_t active = runtime->Load8(rdram, ctx, s);
                if (active == 0u)
                    continue;
                std::fprintf(stderr,
                             "[adxf-slots]  [%2d] 0x%08X act=%u st=%u busy=%u 45=%u 46=%u 47=%u 48=%u 49=%u"
                             " 08=%08X 14=%u 58=%u 5C=%u path=0x%08X\n",
                             i, s, active, runtime->Load8(rdram, ctx, s + 1u), runtime->Load8(rdram, ctx, s + 2u),
                             runtime->Load8(rdram, ctx, s + 0x45u), runtime->Load8(rdram, ctx, s + 0x46u),
                             runtime->Load8(rdram, ctx, s + 0x47u), runtime->Load8(rdram, ctx, s + 0x48u),
                             runtime->Load8(rdram, ctx, s + 0x49u), runtime->Load32(rdram, ctx, s + 8u),
                             runtime->Load32(rdram, ctx, s + 0x14u), runtime->Load32(rdram, ctx, s + 0x58u),
                             runtime->Load32(rdram, ctx, s + 0x5Cu), runtime->Load32(rdram, ctx, s + 0x50u));
            }
        }
        if (gIoWaitOriginal != nullptr)
            gIoWaitOriginal(rdram, ctx, runtime);
    }

    // ---------------------------------------------------------------------------------------------------------
    // GAME READ CLIENT PROBE (TOL_TRACE_DVCI=1) - diagnostic.
    //
    // FUN_001029a8 is the game's block-read client (sid 0x80000595 fn 1). The SJRBF request machine
    // FUN_001ab4f8 turns state 1 into state 9 (device error) exactly when this returns anything but 1, and the
    // DVCI completion poll FUN_001ad220 then latches the entry to 3, which is the ADXF "discard" branch.
    constexpr uint32_t kGameReadPc = 0x001029A8u;
    PS2Runtime::RecompiledFunction gGameReadOriginal = nullptr;

    void gameReadProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t handle = GPR_U32(ctx, 4);
        const uint32_t blocks = GPR_U32(ctx, 5);
        const uint32_t buffer = GPR_U32(ctx, 6);
        const uint32_t desc = GPR_U32(ctx, 7);
        const uint32_t ra = GPR_U32(ctx, 31);

        if (gGameReadOriginal != nullptr)
            gGameReadOriginal(rdram, ctx, runtime);

        const uint32_t ret = GPR_U32(ctx, 2);
        static uint32_t sReads = 0u;
        if (++sReads <= 60u)
        {
            const uint8_t mode = (desc >= 0x00100000u && desc < 0x02000000u)
                                     ? runtime->Load8(rdram, ctx, desc + 2u)
                                     : 0u;
            std::fprintf(stderr, "[cri] gameread handle=%u blocks=%u buf=0x%08X mode=%u ra=0x%08X -> %u\n", handle,
                         blocks, buffer, mode, ra, ret);
        }
    }

    // ---------------------------------------------------------------------------------------------------------
    // CRI PUMP PLACEMENT - the main-thread pump must also service the CRI server.
    //
    // FUN_001982a0 (the ADXT/CRI init) registers the pumps that FUN_001b7688 dispatches when the game calls
    // FUN_0019a080 from inside a wait loop:
    //
    //   single-threaded  slot 5 = FUN_00198230 = FUN_00198260 + FUN_00198280 (CRI server) + FUN_00198210 (SJRBF)
    //   with a worker    slot 5 = FUN_00198210 (SJRBF only), slot 4 = FUN_00198280 (CRI server, on the worker)
    //
    // This title takes the threaded path (FUN_00199428 really creates the worker and it pumps ~310 times), but
    // the loading sequence busy-waits: `while (FUN_00196460(i) != 3) FUN_0019a080();` never yields, and once the
    // worker stops the stream step FUN_0019F298 is never called again. Measured at the stall: the step counter
    // frozen at 310 across 268,000 polls, DAT_0039E838 (the ABXR gate) = 0, the file device idle, the ADXF
    // stream left at state 2 with 0 bytes done - so the DVCI handle can never be credited to 3 and the poll can
    // never return 3. It is the same wall as "the second block never completes", one layer up.
    //
    // The library already contains the single-threaded pump, so use it: slot 5 is registered with the full
    // FUN_00198230 instead of the SJRBF-only FUN_00198210. FUN_00197940 has a re-entrancy guard
    // (DAT_00393208), so a worker that is still alive cannot be corrupted by the main thread pumping too.
    constexpr uint32_t kPumpRegisterPc = 0x001B7378u;
    constexpr uint32_t kSjrbfOnlyPump = 0x00198210u;
    constexpr uint32_t kFullMainThreadPump = 0x00198230u;
    PS2Runtime::RecompiledFunction gPumpRegisterOriginal = nullptr;

    void pumpRegisterProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t slot = GPR_U32(ctx, 4);
        const uint32_t function = GPR_U32(ctx, 5);
        if (slot == 5u && function == kSjrbfOnlyPump)
        {
            SET_GPR_U32(ctx, 5, kFullMainThreadPump);
            static bool sLogged = false;
            if (!sLogged)
            {
                sLogged = true;
                std::fprintf(stderr,
                             "[cri] main-thread pump slot 5: 0x%08X -> 0x%08X (the full CRI server pump; this "
                             "port's main thread never yields to the worker)\n",
                             kSjrbfOnlyPump, kFullMainThreadPump);
            }
        }
        if (gPumpRegisterOriginal != nullptr)
            gPumpRegisterOriginal(rdram, ctx, runtime);
    }

    // NOTE: FUN_0019EE18(stream, sectors) used to be wrapped here (TOL_CRI_WINDOW_FIX) to force the stream
    // window to one request, because stream[+0x14] stayed 0 and FUN_0019EF58 could never see its window
    // satisfied. That window value was a symptom of the size bug (the open reply did not carry the file size)
    // and of the pump bug fixed above. With both fixed the guest sets the window itself and all six archives
    // load without the shim; forcing it instead overwrote the real total (1 sector instead of 436,462 for
    // MOVIE.AFS), i.e. it made correct state wrong. Removed.

    void dvciPollProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        static uint32_t sSawThree = 0u;
        static uint32_t sSawCount = 0u;
        static uint32_t sLoadFive = 0u;
        const uint32_t call = ++sCalls;

        // Entry state, before the original runs: this is exactly what the poll's own ptid/state checks see.
        const uint32_t indexAtEntry = GPR_U32(ctx, 4);
        const uint32_t handleAtEntry = runtime->Load32(rdram, ctx, kDvciHandlePtr);
        uint32_t stateAtEntry = 0xFFu;
        if (handleAtEntry >= 0x00100000u && handleAtEntry < 0x02000000u)
            stateAtEntry = runtime->Load8(rdram, ctx, handleAtEntry + 1u);
        uint32_t countAtEntry = 0u;
        if (indexAtEntry < 16u)
        {
            const uint32_t rec = runtime->Load32(rdram, ctx, kDvciRequestTable + indexAtEntry * 4u);
            if (rec >= 0x00100000u && rec < 0x02000000u)
                countAtEntry = runtime->Load32(rdram, ctx, rec + 8u);
        }
        uint32_t totalAtEntry = 0u;
        uint32_t transferAtEntry = 0u;
        uint32_t consumedAtEntry = 0u;
        if (handleAtEntry >= 0x00100000u && handleAtEntry < 0x02000000u)
        {
            totalAtEntry = runtime->Load32(rdram, ctx, handleAtEntry + 0x0Cu);
            transferAtEntry = runtime->Load32(rdram, ctx, handleAtEntry + 0x1Cu);
            consumedAtEntry = runtime->Load32(rdram, ctx, handleAtEntry + 0x14u);
        }
        const uint32_t progressAtEntry = runtime->Load32(rdram, ctx, kDvciProgress);
        const uint32_t ptidAtEntry = runtime->Load32(rdram, ctx, kDvciLoadIndex);

        // The other half of the comparison the guest makes: FUN_00197668 returns handle[+1], which the credit
        // tick FUN_001972E0 copies from the ADXF stream (handle[+4], stream[+1]). Reading the stream here - at
        // the exact instant the poll samples the handle - is what separates "the poll is early" from "the
        // stream is not where the handle says it is". devBase names the file the stream is really opened on
        // (open hands out slot+1 * 0x100000), so a mismatch is visible immediately.
        uint32_t streamPtr = 0u;
        uint32_t streamState = 0u;
        uint32_t streamTotal = 0u;
        uint32_t streamDoneBytes = 0u;
        uint32_t streamBlocks = 0u;
        uint32_t streamWindow = 0u;
        uint32_t streamDeviceBase = 0u;
        uint32_t streamDeviceState = 0u;
        if (handleAtEntry >= 0x00100000u && handleAtEntry < 0x02000000u)
        {
            streamPtr = runtime->Load32(rdram, ctx, handleAtEntry + 4u);
            if (streamPtr >= 0x00100000u && streamPtr < 0x02000000u && (streamPtr & 3u) == 0u)
            {
                streamState = runtime->Load8(rdram, ctx, streamPtr + 1u);
                streamTotal = runtime->Load32(rdram, ctx, streamPtr + 0x14u);
                streamDoneBytes = runtime->Load32(rdram, ctx, streamPtr + 0x34u);
                streamBlocks = runtime->Load32(rdram, ctx, streamPtr + 0x58u);
                streamWindow = runtime->Load32(rdram, ctx, streamPtr + 0x5Cu);
                const uint32_t fileObject = runtime->Load32(rdram, ctx, streamPtr + 8u);
                if (fileObject >= 0x00100000u && fileObject < 0x02000000u && (fileObject & 3u) == 0u)
                {
                    const uint32_t deviceHandle = runtime->Load32(rdram, ctx, fileObject + 4u);
                    if (deviceHandle >= 0x00100000u && deviceHandle < 0x02000000u)
                    {
                        streamDeviceBase = runtime->Load32(rdram, ctx, deviceHandle + 0x20u);
                        streamDeviceState = runtime->Load8(rdram, ctx, deviceHandle + 2u);
                    }
                }
            }
        }

        if (stateAtEntry == 3u)
            ++sSawThree;
        if (countAtEntry != 0u)
            ++sSawCount;

        if (call <= 6u || (stateAtEntry == 3u && sSawThree <= 20u) || (indexAtEntry == 5u && sLoadFive++ < 10u) ||
            (call % 32u) == 0u)
        {
            std::fprintf(stderr,
                         "[poll-in] #%u frame=%u i=%u ptid=%d state=%u count=%u progress=%u total=%u consumed=%u transfer=%u"
                         " | sState=%u sStream=0x%08X sTotal=%u sDone=%u sBlocks=%u sWin=%u sDevBase=0x%X sDev=%u"
                         " | saw3=%u sawCount=%u\n",
                         call, gFrameTicks, indexAtEntry, static_cast<int32_t>(ptidAtEntry), stateAtEntry, countAtEntry,
                         progressAtEntry, totalAtEntry, consumedAtEntry, transferAtEntry, streamState, streamPtr,
                         streamTotal, streamDoneBytes, streamBlocks, streamWindow, streamDeviceBase,
                         streamDeviceState, sSawThree, sSawCount);
        }
        // Periodic line: the freeze happens with state != 3, so the lines above never fire once it sticks.
        if ((call % 512u) == 0u)
        {
            const uint32_t streamBusy = (streamPtr >= 0x00100000u && streamPtr < 0x02000000u)
                                            ? runtime->Load8(rdram, ctx, streamPtr + 2u)
                                            : 0u;
            const uint32_t streamOpen = (streamPtr >= 0x00100000u && streamPtr < 0x02000000u)
                                            ? runtime->Load8(rdram, ctx, streamPtr + 0x45u)
                                            : 0u;
            const uint32_t streamActive = (streamPtr >= 0x00100000u && streamPtr < 0x02000000u)
                                              ? runtime->Load8(rdram, ctx, streamPtr + 0x49u)
                                              : 0u;
            // FUN_0019F468 refuses to walk the stream table while DAT_0039E838 is held, and the main-thread pump
            // slot 5 only runs FUN_00198210 (SJRBF) when the guest took its threaded path. Both make the step
            // counter stand still, so report the gate and the registered pump entry points.
            const uint32_t abxrGate = runtime->Load32(rdram, ctx, 0x0039E838u);
            const uint32_t slot5Pump = runtime->Load32(rdram, ctx, 0x0049C6A0u + 5u * 0x30u);
            const uint32_t slot4Pump = runtime->Load32(rdram, ctx, 0x0049C6A0u + 4u * 0x30u);
            std::fprintf(stderr,
                         "[poll-stuck] #%u i=%u ptid=%d state=%u count=%u progress=%u total=%u consumed=%u"
                         " | sState=%u sTotal=%u sDone=%u sBlocks=%u sWin=%u sDevBase=0x%X sDev=%u"
                         " | sBusy=%u sOpen=%u sAct=%u steps=%u gate=%u slot5=0x%08X slot4=0x%08X\n",
                         call, indexAtEntry, static_cast<int32_t>(ptidAtEntry), stateAtEntry, countAtEntry,
                         progressAtEntry, totalAtEntry, consumedAtEntry, streamState, streamTotal, streamDoneBytes,
                         streamBlocks, streamWindow, streamDeviceBase, streamDeviceState, streamBusy, streamOpen,
                         streamActive, gAdxfStepCalls, abxrGate, slot5Pump, slot4Pump);
        }

        const bool log = call <= 16u || (call % 512u) == 0u || indexAtEntry == 5u;
        if (gDvciPollOriginal != nullptr)
            gDvciPollOriginal(rdram, ctx, runtime);

        if (log)
        {
            dumpDvci(rdram, ctx, runtime, call, static_cast<int32_t>(GPR_U32(ctx, 2)));
        }
    }

    // DVCI completion fix. FUN_00196460 (the poll) parses the AFS extent table and is
    // supposed to return 3 when handle[8] <= progress. For the small MOVIE.AFS table
    // (22 entries, blocks=1) the recompiled flow falls through to the next-read path
    // and returns the idle stream state (0) without calling FUN_001963a8, so the
    // loading loop in FUN_001664D0 (`while (FUN_00196460(i) != 3)`) never advances
    // past i=5. Once the table has been parsed (progress >= the request's entry
    // count), finish the load the way FUN_001963a8 does and report done.
    PS2Runtime::RecompiledFunction gDvciCompletionPrev = nullptr;

    void dvciCompletionFix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t index = GPR_U32(ctx, 4);
        if (gDvciCompletionPrev != nullptr)
            gDvciCompletionPrev(rdram, ctx, runtime);

        const int32_t result = static_cast<int32_t>(GPR_U32(ctx, 2));
        const uint32_t active = runtime->Load32(rdram, ctx, kDvciLoadIndex);
        const uint32_t handle =
            (index < 16u) ? runtime->Load32(rdram, ctx, kDvciRequestTable + index * 4u) : 0u;
        uint32_t count = 0u;
        if (handle >= 0x00100000u && handle < 0x02000000u)
            count = runtime->Load32(rdram, ctx, handle + 8u);
        const uint32_t progress = runtime->Load32(rdram, ctx, kDvciProgress);
        if (std::getenv("TOL_TRACE_DVCI") != nullptr)
        {
            static uint32_t sFixLogs = 0u;
            ++sFixLogs;
            const bool willComplete =
                (result != 3 && active == index && handle >= 0x00100000u && handle < 0x02000000u &&
                 count != 0u && progress >= count);
            if (willComplete || index == 5u || sFixLogs <= 20u || (sFixLogs % 500u) == 0u)
            {
                std::fprintf(stderr,
                             "[dvci-fix] #%u idx=%u active=%u result=%d count=%u progress=%u done=%d\n",
                             sFixLogs, index, active, result, count, progress, willComplete ? 1 : 0);
            }
        }

        if (result == 3 || index >= 16u)
            return;
        if (active != index)
            return;
        if (handle < 0x00100000u || handle >= 0x02000000u)
            return;
        if (count == 0u || progress < count)
            return;

        if (std::getenv("TOL_TRACE_DVCI") != nullptr)
            std::fprintf(stderr, "[dvci-done] idx=%u count=%u progress=%u\n", index, count, progress);

        runtime->Store32(rdram, ctx, kDvciHandlePtr, 0u);
        runtime->Store32(rdram, ctx, kDvciLoadIndex, 0xFFFFFFFFu);
        runtime->Store32(rdram, ctx, kDvciProgress, 0u);
        runtime->Store32(rdram, ctx, kDvciBlocks, 0u);
        SET_GPR_S32(ctx, 2, 3);
    }
}

namespace tol
{
    // ---------------------------------------------------------------------------------------------------------
    // WORKER 2 BACK-EDGE (fix).
    //
    // 0x1F84B0 is the transfer-queue worker created as a guest thread:
    //     while (queue == 0) yield;
    //     lock; dispatch(queue); reap; unlock;        (loop forever)
    // Its prologue is `addiu sp,sp,-0x20 / sd ra,0x10(sp) / sq s0,0(sp)`. This port enters guest thread
    // entries only once, so the infinite loop used to be bounded by overriding the *entry* - which made
    // every call inside the loop a host call, and a cooperative bail inside the long transfer handler
    // (0x1F8530) unwound past frames host code could not resume (that is why the coroutine experiment in
    // session 91 stalled).
    //
    // Bound it at the two back edges instead:
    //     0x1F8518  b 0x1F84C0   (work done)
    //     0x1F8528  b 0x1F84BC   (idle iteration)
    // Running the real epilogue there returns to the caller after exactly one iteration, while the loop
    // body itself executes as ordinary guest code - lock/handler/reap/unlock are real `jal`s, so
    // dispatchGuestBranch owns the bail and resume bookkeeping and 0x1F8530 resumes at its preemption
    // point instead of restarting.
    void worker2BackEdge(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t sp = GPR_U32(ctx, 29);
        // Restore the saved frame: $s0 at sp+0x00, $ra at sp+0x10, frame size 0x20.
        SET_GPR_VEC(ctx, 16, READ128(sp));
        const uint32_t ra = READ32(sp + 0x10u);
        SET_GPR_U32(ctx, 29, sp + 0x20u);
        SET_GPR_U32(ctx, 31, ra);
        ctx->pc = ra;
    }

    void installWorker2BackEdge(PS2Runtime &runtime)
    {
        runtime.replaceFunction(0x001F8518u, &worker2BackEdge);
        runtime.replaceFunction(0x001F8528u, &worker2BackEdge);
    }

    // ---- Interior entry points whose emitted row has no switch case ---------------------------------
    // Ghidra merges small adjacent routines into one map row, but their addresses keep their own table
    // slots and are reachable (usually through a vtable). The emitted prologue switch only contains the
    // row's internal branch/call targets, so dispatching at such an interior address falls through to the
    // default and *restarts the row at its start* - running code that belongs to a different function.
    //
    // 0x205F80 is the sharpest case yet: the real code there is a one-instruction accessor
    //     0x205F80  jr $ra ; lbu $v0,8($a0)
    // but the map merged it into the *previous* function's epilogue row (entry_00205f68, whose body ends
    // `ld ra,0x20(sp); ...; jr ra; addiu sp,+0x30`). A vtable slot (+0xC of the object at 0x63E3D0) points
    // at the accessor; dispatching there restarted the row at 0x205F68, ran the *previous* function's
    // epilogue with the job's stack, loaded a garbage $ra (0) and returned to pc 0 - parking EE thread 1
    // (identified with TOL_TRACE_PARK's [ret0], which named callee=0x205F80).
    void readByteOffset8Fix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = GPR_U32(ctx, 4);
        SET_GPR_U32(ctx, 2, (obj >= 0x00100000u && obj < PS2_RAM_SIZE) ? runtime->Load8(rdram, ctx, obj + 8u) : 0u);
        ctx->pc = GPR_U32(ctx, 31);
    }

    // The same row also swallows a virtual-call thunk at 0x205F90:
    //     0x205F90  lw $t9,($a0) ; 0x205F94 lw $t9,0x1C($t9) ; 0x205F98 jr $t9
    // It is reachable as a callee (0x2E8FB8 -> 0x205F90), so the row restart ran the epilogue instead and the
    // thread ended at pc 0x00000001. Re-express the thunk: the tail jump leaves $ra set by the caller, so the
    // real method returns to that caller exactly as on hardware.
    void vtableOffset1CThunkFix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = GPR_U32(ctx, 4);
        const uint32_t vtable = (obj >= 0x00100000u && obj < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, obj) : 0u;
        const uint32_t target =
            (vtable >= 0x00100000u && vtable < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, vtable + 0x1Cu) : 0u;
        ctx->pc = target;
        if (!runtime->dispatchGuestBranch(rdram, ctx, target, 0x00205F90u, 0u,
                                          PS2Runtime::GuestBranchKind::IndirectJump, "JR"))
            return;
    }

    // Third entry in the same row: 0x205FA0 is a small "release child + clear fields" function. Its body IS in
    // the emitted row (labels 0x205fa0..), but the switch has no case for it, so a dispatch there restarted the
    // row at 0x205F68 and returned ra=1 (pc=1). Re-express the prologue + child call natively and converge on
    // 0x205FCC, which *is* a case in the row (it does `v0=[s0+4]; [s0+4]=0; [s0+8]=0; ld ra; jr ra`).
    void objectResetFix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t sp = GPR_U32(ctx, 29) - 0x20u;
        SET_GPR_U32(ctx, 29, sp);
        WRITE64(sp + 0x10u, GPR_U64(ctx, 31));
        WRITE128(sp, GPR_VEC(ctx, 16));
        const uint32_t self = GPR_U32(ctx, 4);
        SET_GPR_U32(ctx, 16, self);
        const uint32_t child = (self >= 0x00100000u && self < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, self + 4u) : 0u;
        SET_GPR_U32(ctx, 4, child);
        if (child >= 0x00100000u && child < PS2_RAM_SIZE)
        {
            const uint32_t vtable = runtime->Load32(rdram, ctx, child);
            const uint32_t fn =
                (vtable >= 0x00100000u && vtable < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, vtable + 0x38u) : 0u;
            SET_GPR_U32(ctx, 25, fn);
            SET_GPR_U32(ctx, 31, 0x00205FCCu);
            ctx->pc = fn;
            if (!runtime->dispatchGuestBranch(rdram, ctx, fn, 0x00205FC4u, 0x00205FCCu,
                                              PS2Runtime::GuestBranchKind::IndirectCall, "JALR"))
                return;
        }
        ctx->pc = 0x00205FCCu;
    }
    //
    // The row 0x231E54..0x231EB0 is the sharpest example: 0x231E54 is the deleting tail of the 0x231E20
    // base destructor (`if (deleting) free(this);`), while 0x231E80 / 0x231E90 / 0x231EA0 are three empty
    // destructors (`jr $ra`) that each have their own vtable slot. Entering one of those restarted the row
    // at 0x231E54 and freed whatever $s0 happened to hold - which is how the script-engine object at
    // 0x4E9D70 was freed while the engine global still pointed at it (sessions 95-100). The slot's own
    // instruction is `jr $ra`, so executing exactly that is the faithful behaviour.
    void returnToRa(uint8_t * /*rdram*/, R5900Context *ctx, PS2Runtime * /*runtime*/)
    {
        ctx->pc = GPR_U32(ctx, 31);
    }

    // ---- Thread step-entry codegen gap (0x165220) -----------------------------------------------
    // The game's microkernel dispatches a thread at TCB+0x1B4. For the loader's job thread that pointer is
    // 0x165220, the `step` fragment of entry_00165210 (row 0x165210..0x165250). The dense function table
    // maps every 4-byte slot of the row to entry_00165210, but the emitted prologue switch only contains
    // cases for the row's call continuations (0x165230 / 0x165238). Dispatching at 0x165220 therefore falls
    // through to the default, which starts the body at 0x165210 - the *entry* tail:
    //
    //     0x165210  a0 = *a0 ; j 0x1653F0     -> vtable+0x08  (config)
    //     0x165220  sp -= 0x10 ; sd ra ; jal 0x165400 (a0 = *a0) -> vtable+0x0C (the real step)
    //
    // so the job only ever gets configured, never stepped: [jobcfg] runs, [jobstep]/[thunk] never do, the
    // loader's poll sees the job idle, and its per-frame loop is skipped (sessions 109-114).
    //
    // Re-express the three instructions of the step prologue natively. 0x165400 (the vtable+0x0C thunk) and
    // the continuation 0x165230 both have table slots and switch cases, so the guest body still runs.
    void taskStepEntryFix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool trace = std::getenv("TOL_TRACE_TASKSTEP") != nullptr;
        static uint32_t sCalls = 0u;
        const uint32_t param = GPR_U32(ctx, 4);
        const uint32_t raIn = GPR_U32(ctx, 31);
        const uint32_t spIn = GPR_U32(ctx, 29);
        const uint32_t obj =
            (param >= 0x00100000u && param < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, param) : 0u;

        // 0x165220 addiu sp,sp,-0x10 ; 0x165224 sd $ra,0($sp)
        const uint32_t sp = GPR_U32(ctx, 29) - 0x10u;
        SET_GPR_U32(ctx, 29, sp);
        WRITE64(sp, GPR_U64(ctx, 31));
        // 0x165228 jal 0x165400 with the delay slot's `a0 = *a0` applied first.
        SET_GPR_U32(ctx, 4, obj);
        SET_GPR_U32(ctx, 31, 0x00165230u);

        if (trace)
        {
            ++sCalls;
            if (sCalls <= 12u)
                std::fprintf(stderr,
                             "[taskstep] #%u param=0x%08X obj=0x%08X raIn=0x%08X spIn=0x%08X stackRa=0x%08X\n",
                             sCalls, param, obj, raIn, spIn,
                             (spIn >= 0x00100000u && spIn + 4u < PS2_RAM_SIZE)
                                 ? runtime->Load32(rdram, ctx, spIn)
                                 : 0u);
        }

        ctx->pc = 0x00165400u;
        if (!runtime->dispatchGuestBranch(rdram, ctx, 0x00165400u, 0x00165220u, 0x00165230u,
                                          PS2Runtime::GuestBranchKind::DirectCall, "JAL"))
            return;
        ctx->pc = 0x00165230u;
    }

    // The GS/transfer workers (0x1F8150, 0x1F84B0) are **green threads of the game's own microkernel**
    // (0x1517E0/0x1518C0/0x151CD0, TCBs at 0x407160, contexts at 0x48F590). That microkernel is alive in this
    // port: 0x152200 restores a thread's sp/registers and jumps to its saved pc, 0x15231C saves the current
    // thread and jumps back into the run loop at 0x151F88. The three host-side pumps below were written before
    // that was known and they *mask* it:
    //   * the 0x1F8150 entry override returns to $ra, but a microkernel-dispatched thread has no meaningful $ra
    //     (it is entered by 0x152200, not by a jal), so the thread dies at pc 0;
    //   * worker2BackEdge forces the same early return at 0x1F8518/0x1F8528;
    //   * ioPumpProbe re-enters 0x1F84B0 from the main stack instead of letting the microkernel dispatch it;
    //   * yieldPump runs the save and then discards the yield by restoring $ra.
    // Verified with TOL_TRACE_EE_THREADS=1: thread 1 (main) went Dormant with pc=0 inside the worker-2 loop while
    // the ADX thread spun at 0x198C88. Let the guest body and the microkernel drive them by default;
    // TOL_LEGACY_WORKER_PUMPS=1 restores the old host pumps for A/B.
    bool legacyWorkerPumpsEnabled()
    {
        static const bool enabled = std::getenv("TOL_LEGACY_WORKER_PUMPS") != nullptr;
        return enabled;
    }

    // ---------------------------------------------------------------------------------------------------------
    // GREEN-THREAD (game microkernel) STATE DUMP - diagnostic, TOL_TRACE_GTHREADS=1.
    //
    // The game's own microkernel owns the GS/transfer workers: TCBs at 0x407160 stride 0x210 (state +0x1F0,
    // priority +0x1F1, entry +0x1B0, arg/self +0x1C0, started +0x1F3), a run-queue linked list through
    // +0x1F8/+0x1FC, and per-priority ready counters at 0x48F570. FUN_00151E90 walks that list; a thread that
    // yields (FUN_0015231C) returns to the run loop at 0x151F88, and the run loop then *deletes* the thread
    // unless TCB+0x1AC is non-zero. Print the table so a disappearing thread is visible instead of inferred.
    constexpr uint32_t kGreenTcbBase = 0x00407160u;
    constexpr uint32_t kGreenTcbStride = 0x210u;
    constexpr uint32_t kGreenTcbCount = 64u;
    constexpr uint32_t kGreenReadyCounts = 0x0048F570u;

    void dumpGreenThreads(uint8_t *rdram, PS2Runtime *runtime, R5900Context *ctx, const char *tag)
    {
        std::fprintf(stderr, "[gthreads] %s ready[0..7]=", tag);
        for (uint32_t prio = 0u; prio < 8u; ++prio)
            std::fprintf(stderr, "%s%u", prio ? "," : "",
                         static_cast<unsigned>(runtime->Load16(rdram, ctx, kGreenReadyCounts + prio * 2u)));
        std::fprintf(stderr, "\n");
        for (uint32_t i = 0; i < kGreenTcbCount; ++i)
        {
            const uint32_t tcb = kGreenTcbBase + i * kGreenTcbStride;
            const uint32_t entry = runtime->Load32(rdram, ctx, tcb + 0x1B0u);
            const uint32_t state = runtime->Load8(rdram, ctx, tcb + 0x1F0u);
            const uint32_t prio = runtime->Load8(rdram, ctx, tcb + 0x1F1u);
            const uint32_t started = runtime->Load8(rdram, ctx, tcb + 0x1F3u);
            const uint32_t yieldFlag = runtime->Load32(rdram, ctx, tcb + 0x1ACu);
            const uint32_t resumePc = runtime->Load32(rdram, ctx, tcb + 0x1B4u);
            const uint32_t next = runtime->Load32(rdram, ctx, tcb + 0x1F8u);
            const uint32_t prev = runtime->Load32(rdram, ctx, tcb + 0x1FCu);
            if (entry == 0u && state == 0u && next == 0u && prev == 0u && resumePc == 0u)
                continue;
            std::fprintf(stderr,
                         "[gthreads]   slot=%2u tcb=0x%08X state=%u prio=%u started=%u yield=%u entry=0x%08X "
                         "resume=0x%08X next=0x%08X prev=0x%08X\n",
                         i, tcb, state, prio, started, yieldFlag, entry, resumePc, next, prev);
        }
    }

    // Wraps FUN_0015231C (the yield) so the dump is taken exactly at the point where the run loop decides whether
    // to delete the thread, and prints the context pointer the save actually wrote through.
    constexpr uint32_t kGreenYieldPc = 0x0015231Cu;
    constexpr uint32_t kGreenEnterPc = 0x00152200u;
    constexpr uint32_t kGreenIndexA = 0x003DB1A0u;
    constexpr uint32_t kGreenIndexB = 0x003DB1B0u;
    constexpr uint32_t kGreenIndexC = 0x003DB1C0u;
    constexpr uint32_t kGreenContextArray = 0x0048F590u;
    constexpr uint32_t kGreenTransferHead = 0x003DB390u;
    PS2Runtime::RecompiledFunction gGreenYieldPrev = nullptr;
    PS2Runtime::RecompiledFunction gGreenEnterPrev = nullptr;
    // Set by the transfer waiter (first tell poll) so the dispatch probe logs every turn during the wait,
    // and the TCB table is dumped at the boundaries rather than only at the first twelve yields.
    bool gTransferWaitActive = false;
    uint32_t gWaitTurnLogs = 0u;

    // FUN_00152200 is the "enter thread" half of the microkernel switch: FUN_00151E90 stores the chosen TCB at
    // scheduler-context+0x1C0 (0x48F920) and calls this, which zeroes TCB+0x1AC, restores the thread's registers
    // and jumps to TCB+0x1B4. Logging it names the dispatch order and the resume pc of every turn.
    void greenEnterProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sTurns = 0u;
        ++sTurns;
        if (sTurns <= 40u || (sTurns % 200u) == 0u)
        {
            const uint32_t a = runtime->Load32(rdram, ctx, kGreenIndexA);
            const uint32_t b = runtime->Load32(rdram, ctx, kGreenIndexB);
            const uint32_t c = runtime->Load32(rdram, ctx, kGreenIndexC);
            const uint32_t tcb = runtime->Load32(rdram, ctx, kGreenContextArray + a * b + c);
            const bool readable = tcb >= 0x00100000u && tcb < PS2_RAM_SIZE;
            const uint32_t resume = readable ? runtime->Load32(rdram, ctx, tcb + 0x1B4u) : 0u;
            const uint32_t state = readable ? runtime->Load8(rdram, ctx, tcb + 0x1F0u) : 0u;
            const uint32_t queue = runtime->Load32(rdram, ctx, kGreenTransferHead);
            std::fprintf(stderr,
                         "[gthreads] turn #%u tcb=0x%08X state=%u resume=0x%08X xferQueue=0x%08X ready0=%u ra=0x%08X\n",
                         sTurns, tcb, state, resume, queue,
                         runtime->Load16(rdram, ctx, kGreenReadyCounts), GPR_U32(ctx, 31));
        }
        // While the transfer waiter is parked, every dispatch matters: this is the window in which a pump
        // thread would have to be scheduled.
        if (gTransferWaitActive && gWaitTurnLogs < 120u)
        {
            const uint32_t a = runtime->Load32(rdram, ctx, kGreenIndexA);
            const uint32_t b = runtime->Load32(rdram, ctx, kGreenIndexB);
            const uint32_t c = runtime->Load32(rdram, ctx, kGreenIndexC);
            const uint32_t tcb = runtime->Load32(rdram, ctx, kGreenContextArray + a * b + c);
            const bool readable = tcb >= 0x00100000u && tcb < PS2_RAM_SIZE;
            ++gWaitTurnLogs;
            std::fprintf(stderr,
                         "[wait-turn] #%u tcb=0x%08X entry=0x%08X state=%u prio=%u resume=0x%08X ready1=%u\n",
                         sTurns, tcb, readable ? runtime->Load32(rdram, ctx, tcb + 0x1B0u) : 0u,
                         readable ? runtime->Load8(rdram, ctx, tcb + 0x1F0u) : 0u,
                         readable ? runtime->Load8(rdram, ctx, tcb + 0x1F1u) : 0u,
                         readable ? runtime->Load32(rdram, ctx, tcb + 0x1B4u) : 0u,
                         runtime->Load16(rdram, ctx, kGreenReadyCounts + 2u));
        }
        if (gGreenEnterPrev != nullptr)
            gGreenEnterPrev(rdram, ctx, runtime);

        // TOL_STALL_DUMP=1: the run loop spins *inside* one pump invocation, so a dispatch-entry probe never
        // sees it. FUN_00152200 is called once per green-thread dispatch, which is the cadence we can sample:
        // dump the whole run queue + priority counters every 2 s to see whether the daemon is ever entered.
        static const bool sStallDumpEnv = std::getenv("TOL_STALL_DUMP") != nullptr;
        if (sStallDumpEnv)
        {
            using clock = std::chrono::steady_clock;
            static auto sLast = clock::now() - std::chrono::hours(1);
            static uint32_t sDumps = 0u;
            const auto now = clock::now();
            const bool due =
                sDumps < 3u ||
                std::chrono::duration_cast<std::chrono::milliseconds>(now - sLast).count() >= 2000;
            if (due && sDumps < 300u)
            {
                ++sDumps;
                sLast = now;
                const uint32_t a = runtime->Load32(rdram, ctx, kGreenIndexA);
                const uint32_t b = runtime->Load32(rdram, ctx, kGreenIndexB);
                const uint32_t c = runtime->Load32(rdram, ctx, kGreenIndexC);
                const uint32_t entered = runtime->Load32(rdram, ctx, kGreenContextArray + a * b + c);
                std::fprintf(stderr, "[runq2] dump #%u turns=%u entered=0x%08X\n", sDumps, sTurns, entered);
                dumpGreenThreads(rdram, runtime, ctx, "enter");
            }
        }
    }

    void greenYieldProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t a = runtime->Load32(rdram, ctx, kGreenIndexA);
        const uint32_t b = runtime->Load32(rdram, ctx, kGreenIndexB);
        const uint32_t c = runtime->Load32(rdram, ctx, kGreenIndexC);
        const uint32_t offset = a * b + c;
        const uint32_t block = runtime->Load32(rdram, ctx, kGreenContextArray + offset);
        const bool readable = block >= 0x00100000u && block < PS2_RAM_SIZE;
        static uint32_t sYields = 0u;
        ++sYields;
        // TOL_TRACE_PARK=1: every save/resume of the 0x1B1910 loop, with the register file it stored. The loop
        // resumed on a frame (sp=0x1FFFF20) its prologue never built, so the frame word it loads as $ra is
        // leftover data (1). Log the saved sp/s0/s1 to see where that context came from.
        static const bool sParkEnv = std::getenv("TOL_TRACE_PARK") != nullptr;
        static uint32_t sSave1910 = 0u;
        if (sParkEnv && readable)
        {
            const uint32_t savedPc = runtime->Load32(rdram, ctx, block + 0x1B4u);
            if (savedPc == 0x001B1910u && sSave1910 < 40u)
            {
                ++sSave1910;
                std::fprintf(stderr, "[y1910] #%u block=0x%08X savedPc=0x%08X code=0x%08X sp=0x%08X s0=0x%08X "
                                     "s1=0x%08X ra=0x%08X\n",
                             sSave1910, block, savedPc, runtime->Load32(rdram, ctx, block + 0x1A8u),
                             runtime->Load32(rdram, ctx, block + 0xE0u), runtime->Load32(rdram, ctx, block + 0x60u),
                             runtime->Load32(rdram, ctx, block + 0x70u), GPR_U32(ctx, 31));
            }
        }
        if (sYields <= 12u || (sYields % 200u) == 0u)
        {
            std::fprintf(stderr,
                         "[gthreads] yield #%u A=0x%08X B=0x%08X C=0x%08X offset=0x%X block=0x%08X ra=0x%08X "
                         "sp=0x%08X schedPc=%s0x%08X resumePc=%s0x%08X\n",
                         sYields, a, b, c, offset, block, GPR_U32(ctx, 31), GPR_U32(ctx, 29),
                         readable ? "" : "(?)", readable ? runtime->Load32(rdram, ctx, block + 0x1A8u) : 0u,
                         readable ? "" : "(?)", readable ? runtime->Load32(rdram, ctx, block + 0x1B4u) : 0u);
        }
        if (gGreenYieldPrev != nullptr)
            gGreenYieldPrev(rdram, ctx, runtime);
        if (sYields <= 12u || (sYields % 200u) == 0u)
        {
            std::fprintf(stderr, "[gthreads] yield #%u -> pc=0x%08X ra=0x%08X sp=0x%08X\n", sYields, ctx->pc,
                         GPR_U32(ctx, 31), GPR_U32(ctx, 29));
        }
        if (sYields <= 12u && std::getenv("TOL_TRACE_GTHREADS") != nullptr)
            dumpGreenThreads(rdram, runtime, ctx, "after-yield");
    }

    void installGreenThreadProbe(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_TRACE_GTHREADS") == nullptr && std::getenv("TOL_STALL_DUMP") == nullptr)
            return;
        PS2Runtime::RecompiledFunction yieldFn = runtime.lookupFunction(kGreenYieldPc);
        if (yieldFn == nullptr)
            return;
        gGreenYieldPrev = yieldFn;
        runtime.replaceFunction(kGreenYieldPc, &greenYieldProbe);

        PS2Runtime::RecompiledFunction switchFn = runtime.lookupFunction(kGreenEnterPc);
        if (switchFn != nullptr)
        {
            gGreenEnterPrev = switchFn;
            runtime.replaceFunction(kGreenEnterPc, &greenEnterProbe);
        }
    }

    // ---- Boot-transfer read path (TOL_TRACE_XFER=1) ------------------------------------------------
    // FUN_001f8530 is a guest async file-read state machine, not a device:
    //     open 0x196B88 -> size 0x197550 -> read 0x1970E8 -> tell 0x197638
    //     while (status != 3) { ... }
    // These probes only observe. Each one runs the real recompiled body and then reports the arguments
    // and the result, so "did the read move any bytes?" is answered by measurement instead of by another
    // host-side pump. Nothing here changes guest behaviour.
    PS2Runtime::RecompiledFunction gXferOpenPrev = nullptr;
    PS2Runtime::RecompiledFunction gXferSizePrev = nullptr;
    PS2Runtime::RecompiledFunction gXferReadPrev = nullptr;
    PS2Runtime::RecompiledFunction gXferTellPrev = nullptr;
    PS2Runtime::RecompiledFunction gXferCompletePrev = nullptr;
    PS2Runtime::RecompiledFunction gXferStatePrev = nullptr;
    PS2Runtime::RecompiledFunction gXferDevPosPrev = nullptr;
    PS2Runtime::RecompiledFunction gXferReapPrev = nullptr;
    PS2Runtime::RecompiledFunction gXferSeekPrev = nullptr;
    PS2Runtime::RecompiledFunction gXferPumpPrev = nullptr;
    PS2Runtime::RecompiledFunction gXferSubmitPrev = nullptr;
    PS2Runtime::RecompiledFunction gDvciPumpDriverPrev = nullptr;
    PS2Runtime::RecompiledFunction gDvciCbPrev = nullptr;
    uint32_t gDvciPumpCalls = 0u;
    uint32_t gDvciCbCalls = 0u;
    int gDvciPumpDepth = 0;
    PS2Runtime::RecompiledFunction gFrameTickPrev = nullptr;
    
    PS2Runtime::RecompiledFunction gIoPump2Prev = nullptr;
    uint32_t gIoPump2Calls = 0u;

    bool xferTraceEnabled()
    {
        static const bool enabled = std::getenv("TOL_TRACE_XFER") != nullptr;
        return enabled;
    }

    void xferLog(const char *what, uint32_t call, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3,
                 int32_t result, uint32_t pc)
    {
        std::fprintf(stderr,
                     "[xfer] %s #%u a0=0x%08X a1=0x%08X a2=0x%08X a3=0x%08X -> %d (0x%08X) pc=0x%08X\n",
                     what, call, a0, a1, a2, a3, result, static_cast<uint32_t>(result), pc);
    }

    // The CRI file handle is the structure the read path mutates. In FUN_00196f58 the fields that matter are
    //   +0x01 state (2 == hard EOF, every read returns 0), +0x04 device, +0x08 pending request,
    //   +0x0C cached size, +0x20 position (what FUN_00197638 "tell" returns),
    //   +0x24 dest, +0x28 last request size.
    void xferDumpHandle(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t handle, const char *tag,
                        uint32_t call)
    {
        if (handle < 0x00100000u || handle >= 0x02000000u)
        {
            std::fprintf(stderr, "[xfer] %s #%u handle=0x%08X (not a RAM pointer)\n", tag, call, handle);
            return;
        }
        std::fprintf(stderr,
                     "[xfer] %s #%u handle=0x%08X state=%u dev=0x%08X req=0x%08X size=%d pos=%u dest=0x%08X "
                     "len=%u\n",
                     tag, call, handle, static_cast<unsigned>(runtime->Load8(rdram, ctx, handle + 0x01u)),
                     runtime->Load32(rdram, ctx, handle + 0x04u), runtime->Load32(rdram, ctx, handle + 0x08u),
                     static_cast<int32_t>(runtime->Load32(rdram, ctx, handle + 0x0Cu)),
                     runtime->Load32(rdram, ctx, handle + 0x20u), runtime->Load32(rdram, ctx, handle + 0x24u),
                     runtime->Load32(rdram, ctx, handle + 0x28u));
    }

    void xferOpenProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t a0 = GPR_U32(ctx, 4), a1 = GPR_U32(ctx, 5);
        const uint32_t a2 = GPR_U32(ctx, 6), a3 = GPR_U32(ctx, 7);
        if (gXferOpenPrev != nullptr)
            gXferOpenPrev(rdram, ctx, runtime);
        ++sCalls;
        if (sCalls <= 8u)
        {
            xferLog("open", sCalls, a0, a1, a2, a3, static_cast<int32_t>(GPR_U32(ctx, 2)), ctx->pc);
            xferDumpHandle(rdram, ctx, runtime, GPR_U32(ctx, 2), "open", sCalls);
        }
    }

    void xferSizeProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t a0 = GPR_U32(ctx, 4), a1 = GPR_U32(ctx, 5);
        const uint32_t a2 = GPR_U32(ctx, 6), a3 = GPR_U32(ctx, 7);
        if (gXferSizePrev != nullptr)
            gXferSizePrev(rdram, ctx, runtime);
        ++sCalls;
        if (sCalls <= 8u)
        {
            xferLog("size", sCalls, a0, a1, a2, a3, static_cast<int32_t>(GPR_U32(ctx, 2)), ctx->pc);
            xferDumpHandle(rdram, ctx, runtime, a0, "size", sCalls);
        }
    }

    void xferReadProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        static int64_t sBytes = 0;
        const uint32_t a0 = GPR_U32(ctx, 4), a1 = GPR_U32(ctx, 5);
        const uint32_t a2 = GPR_U32(ctx, 6), a3 = GPR_U32(ctx, 7);
        const uint32_t ra = GPR_U32(ctx, 31);
        // The transfer handler's two call sites (FUN_001f8530): 0x1F85A4 -> ra 0x1F85AC,
        // and 0x1F8718 -> ra 0x1F8720. These are logged unconditionally, because the ordinary
        // counter cap is exactly what hid the handler's read last time.
        const bool fromHandler = (ra == 0x001F85ACu || ra == 0x001F8720u);
        if (fromHandler)
            std::fprintf(stderr,
                         "[xfer] HANDLER-READ enter ra=0x%08X handle=0x%08X blocks=%u dest=0x%08X sp=0x%08X "
                         "pumpDepth=%d frames=%u pumps=%u\n",
                         ra, a0, a1, a2, GPR_U32(ctx, 29), gDvciPumpDepth, gFrameTicks, gDvciPumpCalls);
        if (gXferReadPrev != nullptr)
            gXferReadPrev(rdram, ctx, runtime);
        ++sCalls;
        const int32_t result = static_cast<int32_t>(GPR_U32(ctx, 2));
        if (result > 0)
            sBytes += result;
        if (fromHandler)
            std::fprintf(stderr,
                         "[xfer] HANDLER-READ exit ra=0x%08X pc=0x%08X %s result=%d\n", ra, ctx->pc,
                         ctx->pc == ra ? "RETURNED-OK" : "BAILED", result);
        if (sCalls <= 12u || (sCalls % 64u) == 0u)
        {
            xferLog("read", sCalls, a0, a1, a2, a3, result, ctx->pc);
            std::fprintf(stderr, "[xfer]      caller ra=0x%08X\n", ra);
            std::fprintf(stderr, "[xfer]      total=%lld bytes over %u reads\n",
                         static_cast<long long>(sBytes), sCalls);
            if (sCalls <= 6u)
                xferDumpHandle(rdram, ctx, runtime, a0, "read", sCalls);
        }
    }

    void xferTellProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t a0 = GPR_U32(ctx, 4), a1 = GPR_U32(ctx, 5);
        const uint32_t a2 = GPR_U32(ctx, 6), a3 = GPR_U32(ctx, 7);
        if (gXferTellPrev != nullptr)
            gXferTellPrev(rdram, ctx, runtime);
        ++sCalls;
        if (sCalls == 1u)
        {
            gTransferWaitActive = true;
            dumpGreenThreads(rdram, runtime, ctx, "wait-begin");
        }
        else if (sCalls == 128u || sCalls == 256u)
        {
            dumpGreenThreads(rdram, runtime, ctx, "wait-later");
        }
        if (sCalls <= 12u || (sCalls % 64u) == 0u)
            std::fprintf(stderr, "[xfer]      tell-count#%u pumps=%u cb4=%u ticks=%u frames=%u iopump=%u lock=0x%08X status=0x%08X\n", sCalls,
                         gDvciPumpCalls, gDvciCbCalls, gTickEntries, gFrameTicks, gIoPump2Calls, runtime->Load32(rdram, ctx, GPR_U32(ctx, 28) - 0x7880u), ctx->cop0_status);
        if (sCalls <= 12u || (sCalls % 64u) == 0u)
            std::fprintf(stderr, "[xfer]      host loops=%llu evts=%llu enterGuest=%llu\n",
                         static_cast<unsigned long long>(g_eeRunLoopIterations.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(
                             g_eeProcessPendingEventsCount.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(g_eeEnterGuestCount.load(std::memory_order_relaxed)));
        if (sCalls <= 12u || (sCalls % 64u) == 0u)
            std::fprintf(stderr, "[xfer]      timers t0=%u/%u/%u t1=%u/%u/%u t2=%u/%u/%u\n",
                         runtime->Load32(rdram, ctx, 0x10000000u), runtime->Load32(rdram, ctx, 0x10000010u),
                         runtime->Load32(rdram, ctx, 0x10000020u), runtime->Load32(rdram, ctx, 0x10000800u),
                         runtime->Load32(rdram, ctx, 0x10000810u), runtime->Load32(rdram, ctx, 0x10000820u),
                         runtime->Load32(rdram, ctx, 0x10001000u), runtime->Load32(rdram, ctx, 0x10001010u),
                         runtime->Load32(rdram, ctx, 0x10001020u));
        if (sCalls <= 3u || (sCalls % 512u) == 0u)
            xferDumpHandle(rdram, ctx, runtime, a0, "tell", sCalls);
    }

    // FUN_00197128 is the only writer of handle[0x20] (what "tell" returns): it reaps a finished read and
    // sets pos = device_position - consumed. Counting it answers "does anything complete the request".
    void xferCompleteProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t handle = GPR_U32(ctx, 4);
        const bool ram = handle >= 0x00100000u && handle < 0x02000000u;
        const uint32_t stateIn = ram ? runtime->Load8(rdram, ctx, handle + 1u) : 0u;
        if (gXferCompletePrev != nullptr)
            gXferCompletePrev(rdram, ctx, runtime);
        ++sCalls;
        if (sCalls <= 16u || (sCalls % 256u) == 0u)
            std::fprintf(stderr, "[xfer] complete #%u handle=0x%08X state_in=%u -> %d pos=%u\n", sCalls, handle,
                         stateIn, static_cast<int32_t>(GPR_U32(ctx, 2)),
                         ram ? runtime->Load32(rdram, ctx, handle + 0x20u) : 0u);
    }

    // FUN_00197668 returns handle[1]; the transfer loop spins until it reads 3 (done). Report transitions
    // together with the handle and its device, so "stuck at 2" is distinguishable from "never polled".
    void xferStateProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        static uint32_t sLastHandle = 0u;
        static uint32_t sLastState = 0xFFFFFFFFu;
        const uint32_t handle = GPR_U32(ctx, 4);
        if (gXferStatePrev != nullptr)
            gXferStatePrev(rdram, ctx, runtime);
        ++sCalls;
        const uint32_t state = GPR_U32(ctx, 2) & 0xFFu;
        const bool ram = handle >= 0x00100000u && handle < 0x02000000u;
        if (handle != sLastHandle || state != sLastState)
        {
            sLastHandle = handle;
            sLastState = state;
            std::fprintf(stderr, "[xfer] state #%u handle=0x%08X -> %u\n", sCalls, handle, state);
            if (ram)
            {
                const uint32_t dev = runtime->Load32(rdram, ctx, handle + 4u);
                std::fprintf(stderr,
                             "[xfer]   pos=%u consumed=%u size=%d dest=0x%08X len=%u dev=0x%08X\n",
                             runtime->Load32(rdram, ctx, handle + 0x20u),
                             runtime->Load32(rdram, ctx, handle + 0x14u),
                             static_cast<int32_t>(runtime->Load32(rdram, ctx, handle + 0x0Cu)),
                             runtime->Load32(rdram, ctx, handle + 0x24u),
                             runtime->Load32(rdram, ctx, handle + 0x28u), dev);
                if (dev >= 0x00100000u && dev < 0x02000000u)
                    std::fprintf(stderr, "[xfer]   dev +08=0x%08X +58=0x%08X (position)\n",
                                 runtime->Load32(rdram, ctx, dev + 8u),
                                 runtime->Load32(rdram, ctx, dev + 0x58u));
            }
        }
    }

    // FUN_0019ed88 is the device byte position that FUN_00197128 subtracts the consumed count from.
    void xferDevPosProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t dev = GPR_U32(ctx, 4);
        if (gXferDevPosPrev != nullptr)
            gXferDevPosPrev(rdram, ctx, runtime);
        ++sCalls;
        if (sCalls <= 16u || (sCalls % 256u) == 0u)
            std::fprintf(stderr, "[xfer] devpos #%u dev=0x%08X -> %d\n", sCalls, dev,
                         static_cast<int32_t>(GPR_U32(ctx, 2)));
    }

    // The two helpers that are allowed to reap a pending read (and therefore to run FUN_00197128).
    void xferReapProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t handle = GPR_U32(ctx, 4);
        if (gXferReapPrev != nullptr)
            gXferReapPrev(rdram, ctx, runtime);
        ++sCalls;
        if (sCalls <= 12u || (sCalls % 128u) == 0u)
            std::fprintf(stderr, "[xfer] reap 0x196C98 #%u handle=0x%08X -> %d\n", sCalls, handle,
                         static_cast<int32_t>(GPR_U32(ctx, 2)));
    }

    void xferSeekProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t handle = GPR_U32(ctx, 4);
        if (gXferSeekPrev != nullptr)
            gXferSeekPrev(rdram, ctx, runtime);
        ++sCalls;
        if (sCalls <= 12u || (sCalls % 128u) == 0u)
            std::fprintf(stderr, "[xfer] seek 0x197408 #%u handle=0x%08X off=%d whence=%u -> %d\n", sCalls, handle,
                         static_cast<int32_t>(GPR_U32(ctx, 5)), GPR_U32(ctx, 6),
                         static_cast<int32_t>(GPR_U32(ctx, 2)));
    }

    // The chaining decision in FUN_0019ef58. After each chunk:
    //     dev[0x58] += dev[0x20]                    blocks done
    //     dev[0x34] += dev[0x20] << 11              bytes done
    //     if (blocksDone < remaining) {
    //         if ((bytesDone >> 11) < dev[0x5C]) continue;   // window not reached
    //         if (0xFFFFE < dev[0x5C]) continue;
    //     }
    //     dev[1] = 3;                                DONE
    // so a small dev[0x5C] ends the transfer after one chunk. This prints the fields around every call.
    void xferPumpProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t dev = GPR_U32(ctx, 4);
        const bool ram = dev >= 0x00100000u && dev < 0x02000000u;
        uint32_t before[6] = {};
        const uint32_t offsets[6] = {0x14u, 0x20u, 0x30u, 0x34u, 0x58u, 0x5Cu};
        if (ram)
            for (int i = 0; i < 6; ++i)
                before[i] = runtime->Load32(rdram, ctx, dev + offsets[i]);
        if (gXferPumpPrev != nullptr)
            gXferPumpPrev(rdram, ctx, runtime);
        ++sCalls;
        if (!ram || sCalls > 400u)
            return;
        const uint32_t win = runtime->Load32(rdram, ctx, dev + 0x5Cu);
        // The handler's request uses a 266-block window; the DVCI background path uses 1. Keep the
        // multi-block windows and the first 40 calls, so the handler's chain is visible.
        if (win <= 1u && sCalls > 40u)
            return;
        const uint32_t state = runtime->Load8(rdram, ctx, dev + 1u);
        std::fprintf(stderr,
                     "[xfer] pump #%u dev=0x%08X state=%u | remain=%u chunk=%u total=%u bytes=%u done=%u win=%u "
                     "(was remain=%u chunk=%u bytes=%u done=%u)\n",
                     sCalls, dev, state, runtime->Load32(rdram, ctx, dev + 0x14u),
                     runtime->Load32(rdram, ctx, dev + 0x20u), runtime->Load32(rdram, ctx, dev + 0x30u),
                     runtime->Load32(rdram, ctx, dev + 0x34u), runtime->Load32(rdram, ctx, dev + 0x58u),
                     runtime->Load32(rdram, ctx, dev + 0x5Cu), before[0], before[1], before[3], before[4]);
    }

    // FUN_00196db0 is the submit: it re-arms the device (FUN_0019ee18 -> FUN_0019eda0 zeroes dev[0x34]),
    // then  handle[0x1C] = min(blocks, handle[0xC] - handle[0x14])  and  dev[0x5C] = handle[0x1C].
    // So the window is the request's own block count; this shows which operand is 1.
    void xferSubmitProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t handle = GPR_U32(ctx, 4);
        const uint32_t blocks = GPR_U32(ctx, 5);
        const uint32_t request = GPR_U32(ctx, 6);
        const bool ram = handle >= 0x00100000u && handle < 0x02000000u;
        if (gXferSubmitPrev != nullptr)
            gXferSubmitPrev(rdram, ctx, runtime);
        ++sCalls;
        const uint32_t sizeAfter = ram ? runtime->Load32(rdram, ctx, handle + 0x0Cu) : 0u;
        const uint32_t consumedAfter = ram ? runtime->Load32(rdram, ctx, handle + 0x14u) : 0u;
        const uint32_t windowAfter = ram ? runtime->Load32(rdram, ctx, handle + 0x1Cu) : 0u;
        const uint32_t dev = ram ? runtime->Load32(rdram, ctx, handle + 0x04u) : 0u;
        // Always report a multi-block request: the handler asks for 266 and must not be filtered out by
        // the counter cap again.
        if (!ram || (blocks <= 1u && sCalls > 40u))
            return;
        const uint32_t dev0 = (dev >= 0x00100000u && dev < 0x02000000u) ? runtime->Load32(rdram, ctx, dev) : 0u;
        const uint32_t dev1 = (dev >= 0x00100000u && dev < 0x02000000u) ? runtime->Load8(rdram, ctx, dev + 1u) : 0u;
        const uint32_t dev24 = (dev >= 0x00100000u && dev < 0x02000000u) ? runtime->Load32(rdram, ctx, dev + 0x24u) : 0u;
        std::fprintf(stderr,
                     "[xfer] submit #%u handle=0x%08X blocks=%u request=0x%08X | size=%u consumed=%u "
                     "size-cons=%d -> window=%u dev=0x%08X devWin=%u dev0=0x%08X dev1=%u dev24=0x%08X "
                     "| frames=%u iopump=%u pumps=%u cb4=%u\n",
                     sCalls, handle, blocks, request, sizeAfter, consumedAfter,
                     static_cast<int32_t>(sizeAfter - consumedAfter), windowAfter, dev,
                     (dev >= 0x00100000u && dev < 0x02000000u) ? runtime->Load32(rdram, ctx, dev + 0x5Cu) : 0u,
                     dev0, dev1, dev24, gFrameTicks, gIoPump2Calls, gDvciPumpCalls, gDvciCbCalls);
    }

    // FUN_00197940 is the DVCI pump (kDvciPumpPc); FUN_00198280 is the callback registered into slot 4
    // by FUN_001982a0 (FUN_001b7378(4, 0x198280, 0)). Logging the caller's $ra says which driver runs it,
    // and the timestamps against the handler's submit say when it stops.
    void dvciPumpDriverProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t ra = GPR_U32(ctx, 31);
        ++gDvciPumpDepth;
        if (gDvciPumpDriverPrev != nullptr)
            gDvciPumpDriverPrev(rdram, ctx, runtime);
        --gDvciPumpDepth;
        ++sCalls;
        ++gDvciPumpCalls;
        if (sCalls <= 60u || (sCalls % 64u) == 0u)
            std::fprintf(stderr, "[xfer] dvci-pump #%u ra=0x%08X\n", sCalls, ra);
    }

    void dvciCbProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t ra = GPR_U32(ctx, 31);
        if (gDvciCbPrev != nullptr)
            gDvciCbPrev(rdram, ctx, runtime);
        ++sCalls;
        ++gDvciCbCalls;
        if (sCalls <= 40u || (sCalls % 64u) == 0u)
            std::fprintf(stderr, "[xfer] dvci-cb4 #%u ra=0x%08X\n", sCalls, ra);
    }

    void ioPump2Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t ra = GPR_U32(ctx, 31);
        if (gIoPump2Prev != nullptr)
            gIoPump2Prev(rdram, ctx, runtime);
        ++sCalls;
        ++gIoPump2Calls;
        if (sCalls <= 24u || (sCalls % 64u) == 0u)
            std::fprintf(stderr, "[xfer] iopump #%u ra=0x%08X\n", sCalls, ra);
    }

    void frameTickProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gFrameTickPrev != nullptr)
            gFrameTickPrev(rdram, ctx, runtime);
        ++gFrameTicks;
    }








    // ---- drain probe (TOL_TRACE_DRAIN=1): pure observation of FUN_0019EEC8 ------------------------
    // FUN_0019EEC8 is the device drain:
    //     FUN_0019ee60(dev);  do { do { pump } while (dev[1] != 1); } while (dev[0x24] != 0);
    // It is the natural place to fix "armed but never started", because its whole job is to drive the
    // device to idle. This wrapper only observes first: it records the entry/exit state so the real
    // transitions are known before any behaviour is added.
    PS2Runtime::RecompiledFunction gDrainPrev = nullptr;
    uint32_t gDrainCalls = 0u;

    struct DrainFields
    {
        uint32_t dev0;
        uint8_t state;
        uint8_t busy;
        uint8_t flag3;
        uint32_t remaining;
        uint32_t chunk;
        uint32_t req;
        uint32_t done;
        uint32_t window;
    };

    DrainFields drainRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t dev)
    {
        DrainFields f{};
        if (dev < 0x00100000u || dev >= 0x02000000u)
            return f;
        f.dev0 = runtime->Load32(rdram, ctx, dev);
        f.state = runtime->Load8(rdram, ctx, dev + 1u);
        f.busy = runtime->Load8(rdram, ctx, dev + 2u);
        f.flag3 = runtime->Load8(rdram, ctx, dev + 3u);
        f.remaining = runtime->Load32(rdram, ctx, dev + 0x14u);
        f.chunk = runtime->Load32(rdram, ctx, dev + 0x20u);
        f.req = runtime->Load32(rdram, ctx, dev + 0x24u);
        f.done = runtime->Load32(rdram, ctx, dev + 0x58u);
        f.window = runtime->Load32(rdram, ctx, dev + 0x5Cu);
        return f;
    }

    void drainProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t dev = GPR_U32(ctx, 4);
        const uint32_t returnPc = GPR_U32(ctx, 31);
        const DrainFields in = drainRead(rdram, ctx, runtime, dev);
        if (gDrainPrev != nullptr)
            gDrainPrev(rdram, ctx, runtime);
        ++gDrainCalls;
        const bool bailed = ctx->pc != returnPc;
        const DrainFields out = drainRead(rdram, ctx, runtime, dev);
        // Log the interesting cases in full: first calls, any entry while armed, and any exit transition.
        const bool interesting = gDrainCalls <= 20u || in.state == 2u || in.state != out.state;
        if (interesting && gDrainCalls <= 400u)
            std::fprintf(stderr,
                         "[drain] #%u dev=0x%08X in{dev0=0x%08X st=%u busy=%u f3=%u rem=%u chunk=%u req=0x%08X "
                         "done=%u win=%u} out{st=%u busy=%u rem=%u chunk=%u req=0x%08X done=%u}%s\n",
                         gDrainCalls, dev, in.dev0, in.state, in.busy, in.flag3, in.remaining, in.chunk, in.req,
                         in.done, in.window, out.state, out.busy, out.remaining, out.chunk, out.req, out.done,
                         bailed ? " BAILED" : "");
    }

    void installDrainProbe(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_TRACE_DRAIN") == nullptr)
            return;
        PS2Runtime::RecompiledFunction drain = runtime.lookupFunction(0x0019EEC8u);
        if (drain == nullptr)
        {
            std::fprintf(stderr, "[drain] 0x0019EEC8 is not in the function table\n");
            return;
        }
        gDrainPrev = drain;
        runtime.replaceFunction(0x0019EEC8u, &drainProbe);
        std::fprintf(stderr, "[drain] probe installed on 0x0019EEC8\n");
    }

    // ---- frame-tick start (TOL_XFER_START=1) ------------------------------------------------------
    // The drain cannot fix this: FUN_0019ee60 sees dev[1]==2, dev[2]==0, writes dev[1]=1 and the loop
    // exits, discarding the armed read. The transfer must be *started* (FUN_0019ef58 sets dev[2]=1) before
    // any drain. The load stage runs FUN_001392D0 (frame tick) every iteration, so tick there.
    PS2Runtime::RecompiledFunction gFrameStartPrev = nullptr;
    uint32_t gFrameStarts = 0u;

    bool frameStartEnabled()
    {
        // Default ON: this is the fix that unblocks the boot script load. It gives the load stage
        // (FUN_00166010) the same per-frame FUN_0019a080 pump the frame loop already does, which is what
        // drains the armed CRI read. Measured effect: the boot script lands (script count 5/48 readable),
        // the resource table at 0x003DB6BC populates (ids 1,2,3...), and the script engine starts walking
        // commands. Reproducible. Disable with TOL_XFER_NO_TICK=1 to reproduce the old stall.
        static const bool enabled = std::getenv("TOL_XFER_NO_TICK") == nullptr;
        return enabled;
    }

    void frameStartFix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t returnPc = GPR_U32(ctx, 31);
        if (gFrameStartPrev != nullptr)
            gFrameStartPrev(rdram, ctx, runtime);
        if (ctx->pc != returnPc)
            return; // the frame tick bailed; propagate like generated code

        // TOL_BOOT_DONE experiment: FUN_00204690 registers the loader's "TTL LOOP" state (loader+0x14) with the
        // async-load manager and loops while it is non-zero; the port's completion never arrives, so after the
        // opening movie the loop re-creates unit 1 (measured: 4th [cardinit] mode=1, loaderState=1). When the host
        // film ends, clear that state from a guest turn so the loop takes its normal exit (0x204890) instead.
        static const bool sBootDone = std::getenv("TOL_BOOT_DONE") != nullptr;
        if (sBootDone && gHostMovieEnded.load(std::memory_order_relaxed))
        {
            static bool sBootDoneWritten = false;
            const uint32_t stateAddr = gLoaderStateAddr.load(std::memory_order_relaxed);
            if (!sBootDoneWritten && stateAddr != 0u)
            {
                sBootDoneWritten = true;
                const uint32_t oldValue = runtime->Load32(rdram, ctx, stateAddr);
                runtime->Store32(rdram, ctx, stateAddr, 0u);
                std::fprintf(stderr, "[bootdone] loader state [0x%08X] %u -> 0 (frame tick pc=0x%08X)\n",
                             stateAddr, oldValue, ctx->pc);
            }
        }

        // TOL_TITLE_CHAIN=1: queue the title chain once (see maybeQueueTitleChain; also driven from the VBlank pump).
        static const bool sTitleChain = std::getenv("TOL_TITLE_CHAIN") != nullptr;
        if (sTitleChain && tolTitlePhaseActive())
            maybeQueueTitleChain(runtime, rdram, ctx);
        if (std::getenv("TOL_TITLE_RESUME6") != nullptr)
        {
            static uint32_t sCountdown = 600u;
            static bool sDone = false;
            if (gHostMovieEnded.load(std::memory_order_relaxed) && !sDone)
            {
                if (sCountdown > 0u)
                {
                    --sCountdown;
                }
                else
                {
                    sDone = true;
                    const int rc1 = runtime->eeScheduler().resumeThread(6, false);
                    const int rc2 = runtime->eeScheduler().wakeupThread(6, false);
                    std::fprintf(stderr, "[titlechain] resume+wake tid 6 rc=%d/%d\n", rc1, rc2);
                }
            }
        }
        // TOL_TITLE_WAKE=1: FUN_00258F20 (the unit start's last step) sets manager+0x24=1, kicks the graphics
        // threads and then SleepThread()s. The stream service walk (FUN_00259848) refuses to process its entry
        // while manager+0x24 is 1, so the sleeper must be woken each frame - the reference's VBlank does it.
        static const bool sTitleWake = std::getenv("TOL_TITLE_WAKE") != nullptr;
        if (sTitleWake && runtime->Load32(rdram, ctx, 0x003B9A34u) == 1u)
        {
            const int32_t sleeper = gBusySleeperTid.load(std::memory_order_relaxed);
            if (sleeper > 0)
            {
                const int rc = runtime->eeScheduler().wakeupThread(sleeper, false);
                static uint32_t sWakes = 0u;
                if (++sWakes <= 8u || (sWakes % 300u) == 0u)
                    std::fprintf(stderr, "[titlewake] #%u wake tid=%d rc=%d (mgr24=1)\n", sWakes, sleeper, rc);
            }
        }

        // Gate: the device exists and the pump is not inside itself. Deliberately NOT keyed on the
        // handle/device state: those flip 2 -> 0 -> 3 between ticks (measured), so any state test makes
        // the hook fire once. The frame loop pumps unconditionally every frame; this mirrors that.
        constexpr uint32_t kHandle = 0x00390738u;
        const uint32_t dev = runtime->Load32(rdram, ctx, kHandle + 0x04u);
        if (dev < 0x00100000u || dev >= 0x02000000u)
            return;
        if (runtime->Load8(rdram, ctx, dev + 2u) != 0u) // 1 = the pump is inside itself right now
            return;

        // The frame loop does  ... FUN_00151ff0(0/1/4); ... FUN_0019a080(); ...  once per frame.
        // The load stage (FUN_00166010) runs FUN_001392d0 every iteration but never the IO pump, so an
        // armed read is never drained while a load is in progress.
        //
        // Queued invocation, NOT an inline call: the pump chain (FUN_0019a080 -> FUN_001b7870 ->
        // FUN_001b7688) is emitted as direct C++ tail-calls, which never touch the guest $ra register.
        // An inline call therefore has no legitimate return address and the innermost handler's
        // `jr $ra` lands on whatever was in $ra (measured: source=0xdeadbeef). sp=0 / ra=0 is the
        // contract dispatchIrq uses: the scheduler hands out an invocation stack and treats the
        // function's return as completion.
        constexpr uint32_t kPumpEntry = 0x0019A080u;
        if (runtime->lookupFunction(kPumpEntry) == nullptr)
            return;
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Interrupt;
        invocation.context = *ctx;
        invocation.context.pc = kPumpEntry;
        SET_GPR_U32(&invocation.context, 29, 0u);
        SET_GPR_U32(&invocation.context, 31, 0u);
        runtime->eeScheduler().queueInvocation(std::move(invocation));
        ++gFrameStarts;
        if (gFrameStarts <= 8u || (gFrameStarts % 64u) == 0u)
        {
            const bool devOk = dev >= 0x00100000u && dev < 0x02000000u;
            std::fprintf(stderr,
                         "[xfer] tick-pump #%u queued dev=0x%08X st=%u busy=%u done=%u chunk=%u win=%u\n",
                         gFrameStarts, dev, devOk ? runtime->Load8(rdram, ctx, dev + 1u) : 0u,
                         devOk ? runtime->Load8(rdram, ctx, dev + 2u) : 0u,
                         devOk ? runtime->Load32(rdram, ctx, dev + 0x58u) : 0u,
                         devOk ? runtime->Load32(rdram, ctx, dev + 0x20u) : 0u,
                         devOk ? runtime->Load32(rdram, ctx, dev + 0x5Cu) : 0u);
        }
    }

    void installFrameStartFix(PS2Runtime &runtime)
    {
        if (!frameStartEnabled())
            return;
        PS2Runtime::RecompiledFunction tick = runtime.lookupFunction(0x001392D0u);
        if (tick == nullptr)
            return;
        gFrameStartPrev = tick;
        runtime.replaceFunction(0x001392D0u, &frameStartFix);
        std::fprintf(stderr, "[xfer] frame-start installed on 0x001392D0\n");
    }

    // ---- stream-release unblock (TOL_STREAM_RELEASE=1) --------------------------------------------
    // FUN_00198C60 is a waiter thread:
    //     while (DAT_00394378 == 0) FUN_00198C48();   // FUN_00198C48: DAT_00394320 += 1; return
    //     DAT_00394380 = 1; ExitDeleteThread();
    // FUN_00198C48 does not yield, and per the EE kernel model (09-ps2tek "Thread Scheduler":
    // cooperative, absolute priority, syscall-only) a priority-8 spin starves the priority 16/18/99
    // threads - measured: tid 3/4/6 Ready forever.
    // DAT_00394378 is set only by FUN_00199938, which runs from the audio layer's release path when the
    // refcount DAT_003942c4 reaches 0. The IxAudio/KORG RPCs are short-circuited (they hang), so that
    // open->close cycle never completes. Invoke the guest's own release routine after the spin has
    // clearly made no progress, so the waiter can exit and the starved threads run.
    PS2Runtime::RecompiledFunction gSpinReleasePrev = nullptr;
    uint32_t gSpinReleaseCalls = 0u;

    void spinReleaseProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gSpinReleasePrev != nullptr)
            gSpinReleasePrev(rdram, ctx, runtime);
        if (++gSpinReleaseCalls != 4096u)
            return;
        // Apply exactly the state the audio layer's close would have applied - refcount -> 0 and the six stream
        // flags that FUN_00199938 sets - and nothing else.
        //
        // The previous version called FUN_00199988 inline here. That chain ends in FUN_00199E30, the detach
        // handshake, which spins waiting for DAT_00394380 - a flag the waiter thread sets *after* it leaves its
        // spin loop. Running it inline therefore waits for the very thread that is executing it: measured
        // [adxdet] curThread=2 ra=0xDEADBEF0 (our sentinel), and WakeupThread(2) -> KE_ILLEGAL_THID (-406),
        // because the guest asks thread 2 to wake itself. The deadlock was manufactured by the workaround.
        //
        // With the flags applied instead, the waiter's own code sees DAT_00394378 != 0, sets DAT_00394380 = 1 and
        // exits through ExitDeleteThread - the guest's own path, on the guest's own thread. No guest function is
        // hijacked and no teardown runs off-thread.
        runtime->Store32(rdram, ctx, 0x003942C4u, 0u);   // refcount -> 0
        for (uint32_t flag = 0x00394378u; flag <= 0x003943C8u; flag += 0x10u)
            runtime->Store32(rdram, ctx, flag, 1u);      // the six stream flags of FUN_00199938
        std::fprintf(stderr,
                     "[xfer] stream release applied after %u spins (refcount 0, flags set) - waiter exits by its own code\n",
                     gSpinReleaseCalls);
    }

    void installSpinRelease(PS2Runtime &runtime)
    {
        // Default ON: this completes the ADX lifecycle (refcount 1 -> 0 via the guest's own detach), which
        // is what makes FUN_00199938 set the stream flags. Without it the priority-8 waiter at 0x198C60
        // spins forever and starves the priority 16/18/99 threads, because the EE kernel schedules by
        // absolute priority (09-ps2tek "Thread Scheduler"). TOL_NO_STREAM_RELEASE=1 disables it.
        if (std::getenv("TOL_NO_STREAM_RELEASE") != nullptr)
            return;
        PS2Runtime::RecompiledFunction spin = runtime.lookupFunction(0x00198C48u);
        if (spin == nullptr)
            return;
        gSpinReleasePrev = spin;
        runtime.replaceFunction(0x00198C48u, &spinReleaseProbe);
        std::fprintf(stderr, "[xfer] stream-release hook installed on 0x00198C48\n");
    }

    // ---- ADX attach/detach lifecycle (TOL_TRACE_ADX=1) ---------------------------------------------
    // FUN_001997a8 = attach: at refcount 0 it initialises ADXPS2 and registers callback slot 6
    // (0x198bf8), then DAT_003942c4++. FUN_00199988 / FUN_0019a550 = detach: DAT_003942c4-- and, at
    // exactly 0, run FUN_00199938 which sets the stream flags (0x394378..) the waiter 0x198C60 spins on.
    // If attach never runs, a detach takes the count to -1 and the release branch can never fire.
    PS2Runtime::RecompiledFunction gAdxAttachPrev = nullptr;
    PS2Runtime::RecompiledFunction gAdxDetach1Prev = nullptr;
    PS2Runtime::RecompiledFunction gAdxDetach2Prev = nullptr;
    uint32_t gAdxAttachCalls = 0u;
    uint32_t gAdxDetachCalls = 0u;

    void adxAttachProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t before = static_cast<int32_t>(runtime->Load32(rdram, ctx, 0x003942C4u));
        if (gAdxAttachPrev != nullptr)
            gAdxAttachPrev(rdram, ctx, runtime);
        ++gAdxAttachCalls;
        if (gAdxAttachCalls <= 8u)
            std::fprintf(stderr, "[adx] attach #%u refcount %d -> %d\n", gAdxAttachCalls, before,
                         static_cast<int32_t>(runtime->Load32(rdram, ctx, 0x003942C4u)));
    }

    void adxDetachProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = GPR_U32(ctx, 31);
        const int32_t before = static_cast<int32_t>(runtime->Load32(rdram, ctx, 0x003942C4u));
        if (gAdxDetach1Prev != nullptr)
            gAdxDetach1Prev(rdram, ctx, runtime);
        ++gAdxDetachCalls;
        if (gAdxDetachCalls <= 8u)
            std::fprintf(stderr, "[adx] detach #%u (0x00199988) refcount %d -> %d ra=0x%08X\n", gAdxDetachCalls,
                         before, static_cast<int32_t>(runtime->Load32(rdram, ctx, 0x003942C4u)), ra);
    }

    void adxDetach2Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = GPR_U32(ctx, 31);
        const int32_t before = static_cast<int32_t>(runtime->Load32(rdram, ctx, 0x003942C4u));
        if (gAdxDetach2Prev != nullptr)
            gAdxDetach2Prev(rdram, ctx, runtime);
        ++gAdxDetachCalls;
        if (gAdxDetachCalls <= 8u)
            std::fprintf(stderr, "[adx] detach #%u (0x0019a550) refcount %d -> %d ra=0x%08X\n", gAdxDetachCalls,
                         before, static_cast<int32_t>(runtime->Load32(rdram, ctx, 0x003942C4u)), ra);
    }

    void installAdxLifecycleProbe(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_TRACE_ADX") == nullptr)
            return;
        const struct
        {
            uint32_t pc;
            PS2Runtime::RecompiledFunction probe;
            PS2Runtime::RecompiledFunction *prev;
            const char *name;
        } table[] = {
            {0x001997A8u, &adxAttachProbe, &gAdxAttachPrev, "attach"},
            {0x00199988u, &adxDetachProbe, &gAdxDetach1Prev, "detach1"},
            {0x0019A550u, &adxDetach2Probe, &gAdxDetach2Prev, "detach2"},
        };
        for (const auto &entry : table)
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(entry.pc);
            if (fn == nullptr)
            {
                std::fprintf(stderr, "[adx] 0x%08X (%s) not in function table\n", entry.pc, entry.name);
                continue;
            }
            *entry.prev = fn;
            runtime.replaceFunction(entry.pc, entry.probe);
        }
        std::fprintf(stderr, "[adx] lifecycle probes installed\n");
    }

    // ---- thread creation audit (TOL_TRACE_CREATE=1) ------------------------------------------------
    // CreateThread(ThreadParam*): +0 status, +4 func, +8 stack, +0xC stack_size, +0x10 gp,
    // +0x14 initial_priority, +0x18 current_priority, +0x1C attr, +0x20 option.
    // Logging every creation names the origin of the priority-8 waiter at 0x198C60 and the priority
    // each other thread is created with, which decides whether the starvation is the port's or the game's.
    PS2Runtime::RecompiledFunction gCreateThreadPrev = nullptr;
    uint32_t gCreateThreadCalls = 0u;

    void createThreadProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t param = GPR_U32(ctx, 4);
        const uint32_t ra = GPR_U32(ctx, 31);
        if (param >= 0x00100000u && param < 0x02000000u)
        {
            const uint32_t func = runtime->Load32(rdram, ctx, param + 4u);
            const uint32_t stack = runtime->Load32(rdram, ctx, param + 8u);
            const uint32_t prio = runtime->Load32(rdram, ctx, param + 0x14u);
            ++gCreateThreadCalls;
            if (gCreateThreadCalls <= 40u)
                std::fprintf(stderr, "[create] #%u func=0x%08X prio=%u stack=0x%08X ra=0x%08X%s\n",
                             gCreateThreadCalls, func, prio, stack, ra, func == 0x00198C60u ? "  <-- WAITER" : "");
        }
        if (gCreateThreadPrev != nullptr)
            gCreateThreadPrev(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction gChangePrioPrev = nullptr;

    void changePriorityProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sCalls = 0u;
        const uint32_t tid = GPR_U32(ctx, 4);
        const uint32_t prio = GPR_U32(ctx, 5);
        const uint32_t ra = GPR_U32(ctx, 31);
        if (gChangePrioPrev != nullptr)
            gChangePrioPrev(rdram, ctx, runtime);
        ++sCalls;
        if (sCalls <= 40u)
            std::fprintf(stderr, "[create] setprio tid=%u -> %u ra=0x%08X%s\n", tid, prio, ra,
                         prio == 8u ? "  <-- TO 8" : "");
    }

    void installCreateThreadProbe(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_TRACE_CREATE") == nullptr)
            return;
        PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x001144E0u);
        if (fn == nullptr)
        {
            std::fprintf(stderr, "[create] 0x001144E0 not in function table\n");
            return;
        }
        gCreateThreadPrev = fn;
        runtime.replaceFunction(0x001144E0u, &createThreadProbe);
        PS2Runtime::RecompiledFunction prio = runtime.lookupFunction(0x00114570u);
        if (prio != nullptr)
        {
            gChangePrioPrev = prio;
            runtime.replaceFunction(0x00114570u, &changePriorityProbe);
        }
        std::fprintf(stderr, "[create] probe installed on 0x001144E0 (+0x00114570)\n");
    }

    // ---- boot loop trace (TOL_TRACE_BOOT=1) ------------------------------------------------------
    // FUN_00165ad0 is the game's outer loop:
    //   do { ...load stage...; FUN_00166870(); FUN_00139d50(); ...; do { frame } while (FUN_00153180()==0); } while(true);
    // The thread table ends with tid 1 Dormant at pc=0x41, i.e. the ELF entry returned instead of staying
    // in this loop. These probes show whether the loop and FUN_00139d50 are entered, and how often.
    PS2Runtime::RecompiledFunction gBootLoopPrev = nullptr;
    PS2Runtime::RecompiledFunction gBootStagePrev = nullptr;
    uint32_t gBootLoopEntries = 0u;
    uint32_t gBootStageEntries = 0u;

    void bootLoopProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++gBootLoopEntries;
        if (gBootLoopEntries <= 8u)
            std::fprintf(stderr, "[boot] FUN_00165AD0 (outer loop) entry #%u tid=%d\n", gBootLoopEntries,
                         runtime->eeScheduler().currentThreadId());
        if (gBootLoopPrev != nullptr)
            gBootLoopPrev(rdram, ctx, runtime);
    }

    void bootStageProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++gBootStageEntries;
        if (gBootStageEntries <= 8u)
            std::fprintf(stderr, "[boot] FUN_00139D50 (post-pipeline) entry #%u tid=%d\n", gBootStageEntries,
                         runtime->eeScheduler().currentThreadId());
        if (gBootStagePrev != nullptr)
            gBootStagePrev(rdram, ctx, runtime);
    }

    // One outer iteration, end to end: load stage -> asset pipeline -> its body -> frame loop.
    PS2Runtime::RecompiledFunction gLoadStagePrev = nullptr;
    PS2Runtime::RecompiledFunction gPipePrev = nullptr;
    PS2Runtime::RecompiledFunction gPipeBodyPrev = nullptr;
    PS2Runtime::RecompiledFunction gFramePrev = nullptr;
    uint32_t gBootSeq = 0u;

    void bootEntryExit(const char *name, PS2Runtime::RecompiledFunction &prev, uint8_t *rdram, R5900Context *ctx,
                       PS2Runtime *runtime)
    {
        const uint32_t ra = GPR_U32(ctx, 31);
        const bool logging = gBootSeq < 120u;
        if (logging)
            std::fprintf(stderr, "[boot] %3u %s enter ra=0x%08X\n", ++gBootSeq, name, ra);
        else
            ++gBootSeq;
        if (prev != nullptr)
            prev(rdram, ctx, runtime);
        if (logging)
            std::fprintf(stderr, "[boot] %3u %s exit  pc=0x%08X %s\n", ++gBootSeq, name, ctx->pc,
                         ctx->pc == ra ? "(normal)" : "(bailed)");
        else
            ++gBootSeq;
    }

    void loadStageProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        bootEntryExit("load-stage", gLoadStagePrev, rdram, ctx, runtime);
    }
    void pipelineProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        bootEntryExit("pipeline", gPipePrev, rdram, ctx, runtime);
    }
    void pipelineBodyProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        bootEntryExit("pipe-body", gPipeBodyPrev, rdram, ctx, runtime);
    }
    void frameLoopProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        bootEntryExit("frame", gFramePrev, rdram, ctx, runtime);
    }

    void installBootTrace(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_TRACE_BOOT") == nullptr)
            return;
        const struct
        {
            uint32_t pc;
            PS2Runtime::RecompiledFunction probe;
            PS2Runtime::RecompiledFunction *prev;
            const char *name;
        } table[] = {
            {0x00165AD0u, &bootLoopProbe, &gBootLoopPrev, "outer-loop"},
            {0x00166010u, &loadStageProbe, &gLoadStagePrev, "load-stage"},
            {0x00166870u, &pipelineProbe, &gPipePrev, "pipeline"},
            {0x00164EA0u, &pipelineBodyProbe, &gPipeBodyPrev, "pipe-body"},
            {0x00139D50u, &bootStageProbe, &gBootStagePrev, "stage"},
            {0x00152B70u, &frameLoopProbe, &gFramePrev, "frame"},
        };
        for (const auto &entry : table)
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(entry.pc);
            if (fn == nullptr)
            {
                std::fprintf(stderr, "[boot] 0x%08X (%s) not in function table\n", entry.pc, entry.name);
                continue;
            }
            *entry.prev = fn;
            runtime.replaceFunction(entry.pc, entry.probe);
        }
        std::fprintf(stderr, "[boot] probes installed\n");
    }

    // ---- GS history dump (TOL_TRACE_GSHIST=1) ------------------------------------------------------
    // GS keeps a ring of GSDebugHistoryEntry (512 entries) but starts PAUSED (m_debugHistoryPaused =
    // true), so nothing is recorded until it is unpaused. This unpauses it at the first frame tail and
    // reports, every 30 frames, what the guest actually submitted to the GS: how many GIF tags, register
    // writes, Draw entries, texture transfers and Present events, plus the vertex volume and bounds of
    // the draws and which framebuffer was presented. That separates "the guest submits nothing" from
    // "the guest submits degenerate geometry" - the first question the console-graphics method asks.
    PS2Runtime::RecompiledFunction gGsHistPrev = nullptr;
    uint64_t gGsHistLastSeq = 0u;
    uint32_t gGsHistFrames = 0u;

    void gsHistoryProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gGsHistPrev != nullptr)
            gGsHistPrev(rdram, ctx, runtime);
        static bool sUnpaused = false;
        if (!sUnpaused)
        {
            runtime->gs().setDebugHistoryPaused(false);
            runtime->gs().clearDebugHistory();
            sUnpaused = true;
            std::fprintf(stderr, "[gs] history unpaused\n");
        }
        if ((++gGsHistFrames % 30u) != 0u)
        {
            // TOL_DUMP_VRAM=<path>: write the live 4 MB GS VRAM at chosen frame tails, so the framebuffer
            // the display reads and the framebuffer the draws target can be compared byte for byte.
            // TOL_DUMP_VRAM_FRAMES=<n[,n...]> picks the frame numbers (default 150,400); the logo-card
            // window is around frames 1000..1500, which the default pair never reached.
            if (const char *dumpPath = std::getenv("TOL_DUMP_VRAM"))
            {
                static const char *const sVramFrames = std::getenv("TOL_DUMP_VRAM_FRAMES");
                bool dumpNow = (gGsHistFrames == 150u || gGsHistFrames == 400u);
                if (sVramFrames != nullptr)
                {
                    dumpNow = false;
                    const char *p = sVramFrames;
                    while (*p != '\0')
                    {
                        char *end = nullptr;
                        const unsigned long want = std::strtoul(p, &end, 0);
                        if (end == p)
                            break;
                        if (want == gGsHistFrames)
                        {
                            dumpNow = true;
                        }
                        p = (*end == ',') ? end + 1 : end;
                    }
                }
                if (dumpNow)
                {
                    char finalPath[512];
                    std::snprintf(finalPath, sizeof(finalPath), "%s_%u.bin", dumpPath, gGsHistFrames);
                    if (std::FILE *fp = std::fopen(finalPath, "wb"))
                    {
                        std::fwrite(runtime->memory().getGSVRAM(), 1u, 4u * 1024u * 1024u, fp);
                        std::fclose(fp);
                        std::fprintf(stderr, "[gs] vram dumped at frame %u -> %s\n", gGsHistFrames, finalPath);
                    }
                    char scriptPath[512];
                    std::snprintf(scriptPath, sizeof(scriptPath), "%s_script_%u.bin", dumpPath, gGsHistFrames);
                    if (std::FILE *sf = std::fopen(scriptPath, "wb"))
                    {
                        std::fwrite(runtime->memory().getRDRAM() + 0x01520000u, 1u, 0x10000u, sf);
                        std::fclose(sf);
                        std::fprintf(stderr, "[gs] script window dumped -> %s\n", scriptPath);
                    }
                }
            }
            return;
        }

        const std::vector<GSDebugHistoryEntry> history = runtime->gs().getDebugHistory();
        uint32_t tags = 0u, regs = 0u, draws = 0u, transfers = 0u, presents = 0u;
        uint64_t verts = 0u;
        uint32_t lastDrawPrim = 0u;
        float yMin = 0.0f, yMax = 0.0f;
        uint32_t lastDrawFbp = 0xFFFFFFFFu;
        uint32_t minFbp = 0xFFFFFFFFu, maxFbp = 0u;
        uint32_t displayFbp = 0u, sourceFbp = 0u;
        bool sawPresent = false;
        bool usedPreferred = false;
        // Aggregate the whole window so "the geometry is degenerate" and "the geometry is real but
        // lands off-screen" can be told apart. Coordinates arrive in GS fixed point (x16).
        float allXMin = 1e9f, allXMax = -1e9f, allYMin = 1e9f, allYMax = -1e9f;
        uint32_t degenerate = 0u;
        uint32_t primHist[8] = {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        uint32_t fbpHist[512] = {0u};
        for (const GSDebugHistoryEntry &entry : history)
        {
            if (entry.seq <= gGsHistLastSeq)
                continue;
            switch (entry.kind)
            {
            case GSDebugEventKind::GifTag: ++tags; break;
            case GSDebugEventKind::Register: ++regs; break;
            case GSDebugEventKind::Draw:
                ++draws;
                verts += entry.vertexCount;
                lastDrawPrim = static_cast<uint32_t>(entry.prim.type) & 7u;
                ++primHist[lastDrawPrim];
                yMin = entry.yMin;
                yMax = entry.yMax;
                if (entry.xMin < allXMin) allXMin = entry.xMin;
                if (entry.xMax > allXMax) allXMax = entry.xMax;
                if (entry.yMin < allYMin) allYMin = entry.yMin;
                if (entry.yMax > allYMax) allYMax = entry.yMax;
                if ((entry.xMax - entry.xMin) < 1.0f && (entry.yMax - entry.yMin) < 1.0f)
                    ++degenerate;
                lastDrawFbp = entry.frame.fbp;
                if (entry.frame.fbp < minFbp)
                    minFbp = entry.frame.fbp;
                if (entry.frame.fbp > maxFbp)
                    maxFbp = entry.frame.fbp;
                if (entry.frame.fbp < 512u)
                    ++fbpHist[entry.frame.fbp];
                break;
            case GSDebugEventKind::Transfer: ++transfers; break;
            case GSDebugEventKind::Present:
                ++presents;
                displayFbp = entry.displayFbp;
                sourceFbp = entry.sourceFbp;
                usedPreferred = entry.usedPreferred;
                sawPresent = true;
                break;
            }
        }
        if (!history.empty())
            gGsHistLastSeq = history.back().seq;
        uint64_t maxSeq = 0u;
        uint64_t maxVsync = 0u;
        for (const GSDebugHistoryEntry &entry : history)
        {
            if (entry.seq > maxSeq) maxSeq = entry.seq;
            if (entry.vsyncTick > maxVsync) maxVsync = entry.vsyncTick;
        }
        const uint64_t guestTick = runtime->memory().gs().vsyncTick.load(std::memory_order_acquire);
        std::fprintf(stderr, "[gs]    seqMax=%llu entryTickMax=%llu guestTick=%llu entries=%u\n",
                     static_cast<unsigned long long>(maxSeq), static_cast<unsigned long long>(maxVsync),
                     static_cast<unsigned long long>(guestTick), static_cast<unsigned>(history.size()));
        std::fprintf(stderr,
                     "[gs] f=%u tags=%u regs=%u draws=%u verts=%llu transfers=%u presents=%u"
                     " lastPrim=%u y=[%.1f..%.1f] drawFbp=%u range=[%u..%u] fbp=%u<-%u preferred=%d\n",
                     gGsHistFrames, tags, regs, draws, static_cast<unsigned long long>(verts), transfers, presents,
                     lastDrawPrim, yMin, yMax, lastDrawFbp, minFbp == 0xFFFFFFFFu ? 0u : minFbp, maxFbp, displayFbp, sourceFbp, (sawPresent && usedPreferred) ? 1 : 0);
        std::fprintf(stderr,
                     "[gs]    bounds x=[%.1f..%.1f] y=[%.1f..%.1f] px(x/16) x=[%.1f..%.1f] y=[%.1f..%.1f]"
                     " degenerate=%u prim[0..7]=%u/%u/%u/%u/%u/%u/%u/%u\n",
                     allXMin, allXMax, allYMin, allYMax, allXMin / 16.0f, allXMax / 16.0f, allYMin / 16.0f,
                     allYMax / 16.0f, degenerate, primHist[0], primHist[1], primHist[2], primHist[3], primHist[4],
                     primHist[5], primHist[6], primHist[7]);
        if (minFbp != 0xFFFFFFFFu)
            std::fprintf(stderr, "[gs]    fbp0=%u fbp224=%u\n", fbpHist[0], fbpHist[224]);

        // Per-frame summary: draws, target framebuffer and vertex volume for the newest frames in the
        // ring. Double-buffered games alternate FRAME between two FBPs; seeing which FBP the newest
        // frames draw into, next to the FBP the display registers select, says whether the presented
        // buffer is a frame the guest never finished or the wrong buffer entirely.
        struct FrameDigest
        {
            uint32_t draws = 0u;
            uint64_t verts = 0u;
            uint32_t fbp = 0xFFFFFFFFu;
            bool mixed = false;
        };
        std::map<uint32_t, FrameDigest> digests;
        for (const GSDebugHistoryEntry &entry : history)
        {
            if (entry.kind != GSDebugEventKind::Draw)
                continue;
            FrameDigest &digest = digests[entry.frameIndex];
            ++digest.draws;
            digest.verts += entry.vertexCount;
            if (digest.fbp == 0xFFFFFFFFu)
                digest.fbp = entry.frame.fbp;
            else if (digest.fbp != entry.frame.fbp)
                digest.mixed = true;
        }
        uint32_t shown = 0u;
        for (auto it = digests.rbegin(); it != digests.rend() && shown < 6u; ++it, ++shown)
        {
            std::fprintf(stderr, "[gs]    frame %u draws=%u verts=%llu fbp=%u%s\n", it->first, it->second.draws,
                         static_cast<unsigned long long>(it->second.verts), it->second.fbp,
                         it->second.mixed ? " (mixed)" : "");
        }
        if (std::getenv("TOL_TRACE_GSHIST_DETAIL") != nullptr)
        {
            uint32_t dumped = 0u;
            for (auto it = history.rbegin(); it != history.rend() && dumped < 48u; ++it, ++dumped)
            {
                const GSDebugHistoryEntry &e = *it;
                if (e.kind == GSDebugEventKind::GifTag)
                    std::fprintf(stderr,
                                 "[gsd] seq=%llu frame=%u tag size=%u nloop=%u flg=%u nreg=%u\n",
                                 static_cast<unsigned long long>(e.seq), e.frameIndex, e.gifSizeBytes, e.gifNloop,
                                 static_cast<unsigned>(e.gifFlg), static_cast<unsigned>(e.gifNreg));
                else if (e.kind == GSDebugEventKind::Register)
                    std::fprintf(stderr, "[gsd] seq=%llu frame=%u reg=%02X val=%016llX\n",
                                 static_cast<unsigned long long>(e.seq), e.frameIndex,
                                 static_cast<unsigned>(e.reg), static_cast<unsigned long long>(e.regValue));
                else if (e.kind == GSDebugEventKind::Draw)
                    std::fprintf(stderr, "[gsd] seq=%llu frame=%u draw verts=%u prim=%u fbp=%u\n",
                                 static_cast<unsigned long long>(e.seq), e.frameIndex, e.vertexCount,
                                 static_cast<unsigned>(e.prim.type), e.frame.fbp);
                else
                    std::fprintf(stderr, "[gsd] seq=%llu frame=%u kind=%d\n", static_cast<unsigned long long>(e.seq),
                                 e.frameIndex, static_cast<int>(e.kind));
            }
        }
    }

    void installGsHistoryProbe(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_TRACE_GSHIST") == nullptr && std::getenv("TOL_DUMP_VRAM") == nullptr)
            return;
        PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x00139A20u);
        if (fn == nullptr)
        {
            std::fprintf(stderr, "[gs] 0x00139A20 (frame tail) not in function table\n");
            return;
        }
        gGsHistPrev = fn;
        runtime.replaceFunction(0x00139A20u, &gsHistoryProbe);
        std::fprintf(stderr, "[gs] history probe installed on 0x00139A20\n");
    }

    void installXferProbes(PS2Runtime &runtime)
    {
        if (!xferTraceEnabled())
            return;
        const struct
        {
            uint32_t pc;
            PS2Runtime::RecompiledFunction probe;
            PS2Runtime::RecompiledFunction *prev;
            const char *name;
        } table[] = {
            {0x00196B88u, &xferOpenProbe, &gXferOpenPrev, "open"},
            {0x00197550u, &xferSizeProbe, &gXferSizePrev, "size"},
            {0x001970E8u, &xferReadProbe, &gXferReadPrev, "read"},
            {0x00197638u, &xferTellProbe, &gXferTellPrev, "tell"},
            {0x00197128u, &xferCompleteProbe, &gXferCompletePrev, "complete"},
            {0x00197668u, &xferStateProbe, &gXferStatePrev, "state"},
            {0x0019ED88u, &xferDevPosProbe, &gXferDevPosPrev, "devpos"},
            {0x00196C98u, &xferReapProbe, &gXferReapPrev, "reap"},
            {0x00197408u, &xferSeekProbe, &gXferSeekPrev, "seek"},
            {0x0019EF58u, &xferPumpProbe, &gXferPumpPrev, "pump"},
            {0x00196DB0u, &xferSubmitProbe, &gXferSubmitPrev, "submit"},
            {0x00197940u, &dvciPumpDriverProbe, &gDvciPumpDriverPrev, "dvci-pump"},
            {0x00198280u, &dvciCbProbe, &gDvciCbPrev, "dvci-cb4"},
            {0x001392D0u, &frameTickProbe, &gFrameTickPrev, "frame-tick"},
            {0x0019A080u, &ioPump2Probe, &gIoPump2Prev, "iopump"},
        };
        for (const auto &entry : table)
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(entry.pc);
            if (fn == nullptr)
            {
                std::fprintf(stderr, "[xfer] 0x%08X (%s) is not in the function table\n", entry.pc, entry.name);
                continue;
            }
            *entry.prev = fn;
            runtime.replaceFunction(entry.pc, entry.probe);
            std::fprintf(stderr, "[xfer] probe installed on 0x%08X (%s)\n", entry.pc, entry.name);
        }
    }

    PS2Runtime::RecompiledFunction gOrdCriEndPrev = nullptr;

    // The CRI op channel's SIF end function (0x125A78). Its whole body is
    //     lui v0,0x39 ; lw a0,-0x72c8(v0) ; j 0x114710      -> SignalSema(*(0x388D38))
    //
    // This is the classic interior-entry defect, measured (session 152): the row entry_00125a64 emits a
    // `switch (ctx->pc)` with cases for 0x125ac4/0x125b08/0x125b18 only, so dispatching at 0x125a78 falls
    // through to the row start - which is the tail of a *different* function (`ld ra,0x10(sp) ... jr $ra`).
    // The RPC invocation sets $ra = 0, so that jr leaves pc = 0, the thread is parked, and the completion
    // semaphore is never signalled. The middleware then spins forever in FUN_00233FC0 (poll 0x126248 ->
    // yield 0x15231C -> retry), which is what keeps job-table entry 0 claimed and the screen on NOW LOADING.
    //
    // The row's own code for these three instructions is correct (see the generated file); only the entry
    // is missing. Re-express them here exactly as emitted: `j 0x114710` with a0 = *(0x388D38).
    void criEndFunctionFix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t semaphoreId = runtime->Load32(rdram, ctx, 0x00388D38u);
        static const bool sEnv = std::getenv("TOL_TRACE_RPC") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && sCalls <= 20u)
        {
            std::fprintf(stderr, "[criend] #%u FIX enter -> SignalSema(0x%08X) sp=0x%08X\n", sCalls, semaphoreId,
                         GPR_U32(ctx, 29));
        }
        SET_GPR_U32(ctx, 4, semaphoreId);
        ctx->pc = 0x00114710u;
    }

    void installCriEndFunctionFix(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x00125A78u) != nullptr)
        {
            runtime.replaceFunction(0x00125A78u, &criEndFunctionFix);
        }
    }

    // 0x3059B0 is the child step the AppCell phase machine calls (0x365824: `t9 = child->vtable[0x10]`). Its row
    // (entry_003059a0, 0x3059A0..0x3059D0) is emitted with **no switch (ctx->pc) prologue at all** - the body
    // starts `ctx->pc = 0x3059a0` and runs `lw t9,(a0); lw t9,0x28(t9); jr t9`, i.e. a *different* tail jump. So
    // dispatching at 0x3059B0 (which the phase machine does every step) executed vtable[0x28] instead of the
    // real thunk:
    //     0x3059B0  lw   t9,($a0)
    //     0x3059B4  li   a2,1
    //     0x3059B8  lw   t9,0x18(t9)
    //     0x3059BC  jr   t9
    // Measured consequence: with the wrong method running, the task tree's leaf step (0x301B00) is *never*
    // called (leafStepProbe count = 0 over 45 s) while PCSX2 keeps the leaf live with a successor
    // (leaf+4 = 0x63DA00, busy = 1) - so the tree never advances and the app parks in phase 3.
    // Re-express the four instructions, preserving the caller's $ra exactly like the real tail jump.
    void childStepEntryFix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t obj = GPR_U32(ctx, 4);
        const uint32_t vtable = (obj >= 0x00100000u && obj < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, obj) : 0u;
        const uint32_t target =
            (vtable >= 0x00100000u && vtable < PS2_RAM_SIZE) ? runtime->Load32(rdram, ctx, vtable + 0x18u) : 0u;
        static const bool sEnv = std::getenv("TOL_TRACE_ORDER") != nullptr;
        static uint32_t sCalls = 0u;
        ++sCalls;
        if (sEnv && (sCalls <= 8u || (sCalls % 500u) == 0u))
        {
            std::fprintf(stderr, "[childstep] #%u FIX obj=0x%08X vtbl=0x%08X -> vtable[0x18]=0x%08X a1=0x%08X\n", sCalls,
                         obj, vtable, target, GPR_U32(ctx, 5));
        }
        SET_GPR_U32(ctx, 6, 1u);      // 0x3059B4: li a2,1
        SET_GPR_U32(ctx, 25, target); // t9
        ctx->pc = target;
        if (!runtime->dispatchGuestBranch(rdram, ctx, target, 0x003059B8u, 0u,
                                          PS2Runtime::GuestBranchKind::IndirectJump, "JR"))
            return;
    }

    void installChildStepEntryFix(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x003059B0u) != nullptr)
        {
            runtime.replaceFunction(0x003059B0u, &childStepEntryFix);
        }
    }

    // One-time bootstrap the movie update needs before 0x264AE8 can reach 0x267CA0: the reference picture
    // slot block (when the parser has not filled it) and the host IPU stream. Safe to call every frame.
    void moviePumpBootstrap(PS2Runtime &runtime, uint8_t *rdram, R5900Context *ctx)
    {
        // Resolve the movie object the first time. The reference path 0x265688/0x267580 is reached
        // without going through 0x268570, so gMovieObj may still be 0: the movie object is the one
        // whose +0x1C70 holds a valid player state.
        if (gMovieObj < 0x00100000u || gMovieObj + 0x1C74u >= PS2_RAM_SIZE)
        {
            constexpr uint32_t kKnownMovieObject = 0x00B64A40u;
            const uint32_t st = runtime.Load32(rdram, ctx, kKnownMovieObject + 0x1C70u);
            if (st >= 0x00100000u && st + 0x200u < PS2_RAM_SIZE)
            {
                gMovieObj = kKnownMovieObject;
                std::fprintf(stderr, "[pump-frame] resolved movie object 0x%08X state=0x%08X\n", gMovieObj, st);
            }
        }
        if (gMovieObj < 0x00100000u || gMovieObj + 0x1C74u >= PS2_RAM_SIZE)
            return;
        const uint32_t state = runtime.Load32(rdram, ctx, gMovieObj + 0x1C70u);
        if (state < 0x00100000u || state + 0x200u >= PS2_RAM_SIZE)
            return;
        if (std::getenv("TOL_HOLD_ACTIVE") != nullptr)
            runtime.Store32(rdram, ctx, 0x003BB2C0u, 1u);
        uint32_t picCount = runtime.Load32(rdram, ctx, state + 0x168u);
        if (std::getenv("TOL_SLOT_COPY") != nullptr && picCount == 0u)
        {
            static bool sLoaded = false;
            static uint8_t sBlock[0x1E0] = {};
            static size_t sLen = 0u;
            if (!sLoaded)
            {
                sLoaded = true;
                const char *path = std::getenv("TOL_SLOT_FILE");
                if (path == nullptr)
                    path = "logs/ref_slots/movie_slots.bin";
                std::ifstream f(path, std::ios::binary);
                if (f)
                {
                    f.read(reinterpret_cast<char *>(sBlock), sizeof(sBlock));
                    sLen = static_cast<size_t>(f.gcount());
                }
            }
            if (sLen == sizeof(sBlock))
            {
                for (size_t i = 0u; i < sLen; ++i)
                    runtime.Store8(rdram, ctx, state + 0x160u + static_cast<uint32_t>(i), sBlock[i]);
                runtime.Store32(rdram, ctx, state + 0x16Cu + 0xDCu, 0u);
                runtime.Store32(rdram, ctx, state + 0x16Cu + 0xDCu + 4u, 0u);
                picCount = runtime.Load32(rdram, ctx, state + 0x168u);
                std::fprintf(stderr, "[pump-frame] copied slots count=%u mode160=%u\n", picCount,
                             runtime.Load32(rdram, ctx, state + 0x160u));
            }
        }
        if (std::getenv("TOL_IPU_HOST_STREAM") != nullptr)
        {
            static bool sHost = false;
            if (!sHost)
            {
                sHost = true;
                const char *path = std::getenv("TOL_IPU_HOST_FILE");
                if (path == nullptr)
                    path = "data/CD/AFS/MOVIE.AFS";
                unsigned long long off = 0x800ull;
                if (const char *o = std::getenv("TOL_IPU_HOST_OFFSET"))
                    off = std::strtoull(o, nullptr, 0);
                unsigned long long len = 0ull;
                if (const char *l = std::getenv("TOL_IPU_HOST_LENGTH"))
                    len = std::strtoull(l, nullptr, 0);
                ps2x::ipu::host_stream_open(path, off, len);
                runtime.Store32(rdram, ctx, 0x1000B410u, 0x00926100u);
                runtime.Store32(rdram, ctx, 0x1000B420u, 0x00004000u);
                runtime.Store32(rdram, ctx, 0x1000B400u, 0x00000100u);
                std::fprintf(stderr, "[pump-frame] host stream %s off=0x%llx\n", path, off);
            }
            // Keep feeding: when the previous chunk completed, start the next one. The host cursor
            // continues, so the decoder sees one continuous bitstream in ring-sized pieces.
            if (ps2x::ipu::host_stream_active() &&
                (runtime.Load32(rdram, ctx, 0x1000B400u) & 0x00000100u) == 0u)
            {
                runtime.Store32(rdram, ctx, 0x1000B410u, 0x00926100u);
                runtime.Store32(rdram, ctx, 0x1000B420u, 0x00004000u);
                runtime.Store32(rdram, ctx, 0x1000B400u, 0x00000100u);
            }
        }
    }

#ifdef TOL_HAS_SDLGPU
    // TOL_HOST_MOVIE: decode the opening movie (MOVIE.AFS member 0) on the host and hand RGBA frames to the
    // presenter (tol_host_movie::publish in sdlgpu_backend.cpp). The guest's CRI/Sofdec reader never runs in
    // this port, so this is the reliable path. Decode only; the guest path is untouched.
    namespace
    {
        // Dynamic FFmpeg. The prebuilt import libs do not resolve under lld-link in this target, so the player
        // resolves the handful of av* entry points from the staged DLLs at runtime. The headers only provide
        // types and constants; no FFmpeg symbol is referenced from this translation unit.
        struct AvDyn
        {
            HMODULE avutil = nullptr;
            HMODULE avcodec = nullptr;
            HMODULE avformat = nullptr;
            HMODULE swscale = nullptr;
            decltype(&av_malloc) p_av_malloc = nullptr;
            decltype(&av_frame_alloc) p_av_frame_alloc = nullptr;
            decltype(&av_packet_alloc) p_av_packet_alloc = nullptr;
            decltype(&av_packet_unref) p_av_packet_unref = nullptr;
            decltype(&avformat_alloc_context) p_avformat_alloc_context = nullptr;
            decltype(&avio_alloc_context) p_avio_alloc_context = nullptr;
            decltype(&avformat_open_input) p_avformat_open_input = nullptr;
            decltype(&avformat_find_stream_info) p_avformat_find_stream_info = nullptr;
            decltype(&av_read_frame) p_av_read_frame = nullptr;
            decltype(&avcodec_find_decoder) p_avcodec_find_decoder = nullptr;
            decltype(&avcodec_alloc_context3) p_avcodec_alloc_context3 = nullptr;
            decltype(&avcodec_parameters_to_context) p_avcodec_parameters_to_context = nullptr;
            decltype(&avcodec_open2) p_avcodec_open2 = nullptr;
            decltype(&avcodec_send_packet) p_avcodec_send_packet = nullptr;
            decltype(&avcodec_receive_frame) p_avcodec_receive_frame = nullptr;
            decltype(&sws_getContext) p_sws_getContext = nullptr;
            decltype(&sws_scale) p_sws_scale = nullptr;
            decltype(&sws_freeContext) p_sws_freeContext = nullptr;
            bool ready = false;

            bool load()
            {
                if (ready)
                    return true;
                // Load from the executable's own directory explicitly: tol is launched with a different
                // working directory and the default search does not always include the app dir here.
                char exePath[MAX_PATH] = {};
                GetModuleFileNameA(nullptr, exePath, MAX_PATH);
                std::string exeDir(exePath);
                const std::size_t slash = exeDir.find_last_of("\\/");
                if (slash != std::string::npos)
                    exeDir.resize(slash);
                auto open = [&exeDir](const char *a, const char *b) -> HMODULE {
                    const std::string pa = exeDir.empty() ? std::string(a) : exeDir + "\\" + a;
                    HMODULE h = LoadLibraryA(pa.c_str());
                    if (h == nullptr && b != nullptr)
                    {
                        const std::string pb = exeDir.empty() ? std::string(b) : exeDir + "\\" + b;
                        h = LoadLibraryA(pb.c_str());
                    }
                    if (h == nullptr)
                        std::fprintf(stderr, "[hostmovie] LoadLibrary %s failed err=%lu (exeDir '%s')\n", a,
                                     static_cast<unsigned long>(GetLastError()), exeDir.c_str());
                    return h;
                };
                avutil = open("avutil-59.dll", "avutil.dll");
                avcodec = open("avcodec-61.dll", "avcodec.dll");
                avformat = open("avformat-61.dll", "avformat.dll");
                swscale = open("swscale-8.dll", "swscale.dll");
                if (avutil == nullptr || avcodec == nullptr || avformat == nullptr || swscale == nullptr)
                    return false;
                auto get = [](HMODULE m, const char *n) -> void * {
                    return m != nullptr ? reinterpret_cast<void *>(GetProcAddress(m, n)) : nullptr;
                };
                p_av_malloc = reinterpret_cast<decltype(p_av_malloc)>(get(avutil, "av_malloc"));
                p_av_frame_alloc = reinterpret_cast<decltype(p_av_frame_alloc)>(get(avutil, "av_frame_alloc"));
                p_av_packet_alloc = reinterpret_cast<decltype(p_av_packet_alloc)>(get(avcodec, "av_packet_alloc"));
                p_av_packet_unref = reinterpret_cast<decltype(p_av_packet_unref)>(get(avcodec, "av_packet_unref"));
                p_avformat_alloc_context = reinterpret_cast<decltype(p_avformat_alloc_context)>(
                    get(avformat, "avformat_alloc_context"));
                p_avio_alloc_context =
                    reinterpret_cast<decltype(p_avio_alloc_context)>(get(avformat, "avio_alloc_context"));
                p_avformat_open_input =
                    reinterpret_cast<decltype(p_avformat_open_input)>(get(avformat, "avformat_open_input"));
                p_avformat_find_stream_info = reinterpret_cast<decltype(p_avformat_find_stream_info)>(
                    get(avformat, "avformat_find_stream_info"));
                p_av_read_frame = reinterpret_cast<decltype(p_av_read_frame)>(get(avformat, "av_read_frame"));
                p_avcodec_find_decoder =
                    reinterpret_cast<decltype(p_avcodec_find_decoder)>(get(avcodec, "avcodec_find_decoder"));
                p_avcodec_alloc_context3 = reinterpret_cast<decltype(p_avcodec_alloc_context3)>(
                    get(avcodec, "avcodec_alloc_context3"));
                p_avcodec_parameters_to_context = reinterpret_cast<decltype(p_avcodec_parameters_to_context)>(
                    get(avcodec, "avcodec_parameters_to_context"));
                p_avcodec_open2 = reinterpret_cast<decltype(p_avcodec_open2)>(get(avcodec, "avcodec_open2"));
                p_avcodec_send_packet =
                    reinterpret_cast<decltype(p_avcodec_send_packet)>(get(avcodec, "avcodec_send_packet"));
                p_avcodec_receive_frame =
                    reinterpret_cast<decltype(p_avcodec_receive_frame)>(get(avcodec, "avcodec_receive_frame"));
                p_sws_getContext = reinterpret_cast<decltype(p_sws_getContext)>(get(swscale, "sws_getContext"));
                p_sws_scale = reinterpret_cast<decltype(p_sws_scale)>(get(swscale, "sws_scale"));
                p_sws_freeContext = reinterpret_cast<decltype(p_sws_freeContext)>(get(swscale, "sws_freeContext"));
                ready = p_av_malloc && p_av_frame_alloc && p_av_packet_alloc && p_av_packet_unref &&
                        p_avformat_alloc_context && p_avio_alloc_context && p_avformat_open_input &&
                        p_avformat_find_stream_info && p_av_read_frame && p_avcodec_find_decoder &&
                        p_avcodec_alloc_context3 && p_avcodec_parameters_to_context && p_avcodec_open2 &&
                        p_avcodec_send_packet && p_avcodec_receive_frame && p_sws_getContext && p_sws_scale &&
                        p_sws_freeContext;
                if (!ready)
                    std::fprintf(stderr,
                                 "[hostmovie] proc load av_malloc=%d frame_alloc=%d open_input=%d "
                                 "find_decoder=%d open2=%d sws_get=%d\n",
                                 p_av_malloc != nullptr, p_av_frame_alloc != nullptr,
                                 p_avformat_open_input != nullptr, p_avcodec_find_decoder != nullptr,
                                 p_avcodec_open2 != nullptr, p_sws_getContext != nullptr);
                return ready;
            }
        };
        static AvDyn gAv;

        struct HostMovieState
        {
            AVFormatContext *fmt = nullptr;
            AVCodecContext *dec = nullptr;
            SwsContext *sws = nullptr;
            AVFrame *frame = nullptr;
            AVPacket *packet = nullptr;
            std::uint8_t *rgba = nullptr;
            std::FILE *file = nullptr;
            std::uint64_t base = 0u;
            std::uint64_t size = 0u;
            std::uint64_t pos = 0u;
            int videoIndex = -1;
            int rgbaW = 0;
            int rgbaH = 0;
            double fps = 30.0;
            double durationSec = 0.0;
            std::uint64_t framesDecoded = 0u;
            std::uint64_t published = 0u;
            bool open = false;
            bool eof = false;
            bool started = false;
            bool cleared = false;
        };

        static std::uint32_t hostMovieLe32(const std::uint8_t *p)
        {
            return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
                   (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
        }

        static int hostMovieRead(void *opaque, std::uint8_t *buf, int bufSize)
        {
            auto *s = static_cast<HostMovieState *>(opaque);
            if (s->pos >= s->size)
                return AVERROR_EOF;
            const int n = static_cast<int>(
                std::min<std::uint64_t>(static_cast<std::uint64_t>(bufSize), s->size - s->pos));
            if (std::fseek(s->file, static_cast<long>(s->base + s->pos), SEEK_SET) != 0)
                return AVERROR_EOF;
            const std::size_t r = std::fread(buf, 1, static_cast<std::size_t>(n), s->file);
            s->pos += r;
            return static_cast<int>(r);
        }

        static std::int64_t hostMovieSeek(void *opaque, std::int64_t offset, int whence)
        {
            auto *s = static_cast<HostMovieState *>(opaque);
            if (whence == AVSEEK_SIZE)
                return static_cast<std::int64_t>(s->size);
            std::int64_t np = 0;
            if (whence == SEEK_SET)
                np = offset;
            else if (whence == SEEK_CUR)
                np = static_cast<std::int64_t>(s->pos) + offset;
            else if (whence == SEEK_END)
                np = static_cast<std::int64_t>(s->size) + offset;
            else
                return -1;
            if (np < 0)
                np = 0;
            if (static_cast<std::uint64_t>(np) > s->size)
                np = static_cast<std::int64_t>(s->size);
            s->pos = static_cast<std::uint64_t>(np);
            return np;
        }

        static bool hostMovieOpen(HostMovieState &s)
        {
            const char *path = std::getenv("TOL_HOST_MOVIE_FILE");
            if (path == nullptr || *path == '\0')
                path = "data/CD/AFS/MOVIE.AFS";
            s.file = std::fopen(path, "rb");
            if (s.file == nullptr)
            {
                std::fprintf(stderr, "[hostmovie] cannot open %s\n", path);
                return false;
            }
            std::uint8_t hdr[16] = {};
            if (std::fread(hdr, 1, 16, s.file) != 16 || std::memcmp(hdr, "AFS\0", 4) != 0)
            {
                std::fprintf(stderr, "[hostmovie] %s is not an AFS archive\n", path);
                return false;
            }
            s.base = hostMovieLe32(hdr + 8);   // member 0 offset
            s.size = hostMovieLe32(hdr + 12);  // member 0 size
            s.pos = 0;
            std::fseek(s.file, 0, SEEK_SET);

            if (!gAv.load())
            {
                std::fprintf(stderr, "[hostmovie] FFmpeg DLLs not found\n");
                return false;
            }
            auto *iobuf = static_cast<unsigned char *>(gAv.p_av_malloc(1u << 15));
            AVIOContext *avio = gAv.p_avio_alloc_context(iobuf, 1 << 15, 0, &s, hostMovieRead, nullptr, hostMovieSeek);
            if (avio == nullptr)
                return false;
            s.fmt = gAv.p_avformat_alloc_context();
            if (s.fmt == nullptr)
                return false;
            s.fmt->pb = avio;
            s.fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
            if (gAv.p_avformat_open_input(&s.fmt, nullptr, nullptr, nullptr) < 0)
            {
                std::fprintf(stderr, "[hostmovie] avformat_open_input failed\n");
                return false;
            }
            if (gAv.p_avformat_find_stream_info(s.fmt, nullptr) < 0)
                return false;
            for (unsigned i = 0; i < s.fmt->nb_streams; ++i)
            {
                if (s.fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
                {
                    s.videoIndex = static_cast<int>(i);
                    break;
                }
            }
            if (s.videoIndex < 0)
                return false;
            AVStream *videoStream = s.fmt->streams[s.videoIndex];
            {
                const AVRational fr = videoStream->avg_frame_rate.num ? videoStream->avg_frame_rate
                                                                     : videoStream->r_frame_rate;
                const double f = av_q2d(fr);
                if (f > 1.0 && f < 240.0)
                    s.fps = f;
            }
            // Content duration, used to release the guest boot loop a couple of seconds before the film ends
            // (the guest's own decoder reaches EOF slightly ahead of the wall-clock paced host decoder).
            if (s.fmt->duration != AV_NOPTS_VALUE && s.fmt->duration > 0)
                s.durationSec = static_cast<double>(s.fmt->duration) / static_cast<double>(AV_TIME_BASE);
            else if (videoStream->duration != AV_NOPTS_VALUE && videoStream->duration > 0)
                s.durationSec = static_cast<double>(videoStream->duration) * av_q2d(videoStream->time_base);
            std::fprintf(stderr, "[hostmovie] duration=%.2fs fps=%.2f\n", s.durationSec, s.fps);
            AVCodecParameters *par = videoStream->codecpar;
            const AVCodec *codec = gAv.p_avcodec_find_decoder(par->codec_id);
            if (codec == nullptr)
                return false;
            s.dec = gAv.p_avcodec_alloc_context3(codec);
            if (s.dec == nullptr || gAv.p_avcodec_parameters_to_context(s.dec, par) < 0 ||
                gAv.p_avcodec_open2(s.dec, codec, nullptr) < 0)
                return false;
            s.packet = gAv.p_av_packet_alloc();
            s.frame = gAv.p_av_frame_alloc();
            s.open = s.packet != nullptr && s.frame != nullptr;
            std::fprintf(stderr, "[hostmovie] %s member0 off=0x%llX size=%llu codec=%s %dx%d\n", path,
                         static_cast<unsigned long long>(s.base), static_cast<unsigned long long>(s.size),
                         codec->name != nullptr ? codec->name : "?", par->width, par->height);
            return s.open;
        }

        static void hostMoviePublishRgba(HostMovieState &s)
        {
            const int w = s.frame->width;
            const int h = s.frame->height;
            if (w <= 0 || h <= 0)
                return;
            if (s.sws == nullptr || s.rgbaW != w || s.rgbaH != h)
            {
                if (s.sws != nullptr)
                    gAv.p_sws_freeContext(s.sws);
                s.sws = gAv.p_sws_getContext(w, h, static_cast<AVPixelFormat>(s.frame->format), w, h,
                                             AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
                s.rgbaW = w;
                s.rgbaH = h;
                if (s.rgba == nullptr)
                    s.rgba = static_cast<std::uint8_t *>(
                        gAv.p_av_malloc(static_cast<std::size_t>(w) * h * 4u + 64u));
            }
            if (s.sws == nullptr || s.rgba == nullptr)
                return;
            std::uint8_t *dst[4] = {s.rgba, nullptr, nullptr, nullptr};
            int dstStride[4] = {w * 4, 0, 0, 0};
            gAv.p_sws_scale(s.sws, s.frame->data, s.frame->linesize, 0, h, dst, dstStride);
            tol_host_movie::publish(s.rgba, static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
            ++s.published;
            gHostMovieActive.store(true, std::memory_order_relaxed);
        }

        static bool hostMovieDecodeOne(HostMovieState &s)
        {
            for (;;)
            {
                const int ret = gAv.p_avcodec_receive_frame(s.dec, s.frame);
                if (ret == 0)
                {
                    hostMoviePublishRgba(s);
                    return true;
                }
                if (ret == AVERROR(EAGAIN))
                {
                    if (gAv.p_av_read_frame(s.fmt, s.packet) < 0)
                    {
                        s.eof = true;
                        return false;
                    }
                    if (s.packet->stream_index == s.videoIndex)
                        gAv.p_avcodec_send_packet(s.dec, s.packet);
                    gAv.p_av_packet_unref(s.packet);
                    continue;
                }
                s.eof = true;
                return false;
            }
        }

        // Wall-clock decode worker: advances the film to the frame that should be on screen now, independent
        // of the guest VBlank rate (which runs at the emulation speed). Publishes into the backend's buffer;
        // the runtime present hook then shows it every loop iteration.
        static void hostMovieWorker()
        {
            HostMovieState s;
            std::chrono::steady_clock::time_point start{};
            for (;;)
            {
                if (!s.started)
                {
                    // Start where the game's own opening movie starts: right after the three logo cards, when
                    // the movie-phase loader node is built. MOVIE.MBS is opened much earlier (during boot), so
                    // using it would cover the cards. TOL_HOST_MOVIE_NOW=1 starts immediately (test), and
                    // TOL_HOST_MOVIE_EARLY=1 restores the old MOVIE.MBS-open trigger.
                    static const bool sNow = std::getenv("TOL_HOST_MOVIE_NOW") != nullptr;
                    static const bool sEarly = std::getenv("TOL_HOST_MOVIE_EARLY") != nullptr;
                    const bool ready = sNow || (sEarly ? gHostMovieRequested.load(std::memory_order_relaxed)
                                                       : gMovieLoaderBuilt.load(std::memory_order_relaxed));
                    if (!ready)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(16));
                        continue;
                    }
                    // Let the guest draw its own "NOW LOADING" screen first: it appears as the movie loader takes
                    // over, right after the logo cards. TOL_BOOT_LOADING_MS overrides the hold (0 = start at once).
                    if (!sNow)
                    {
                        static const auto sLoadHold = std::chrono::milliseconds([] {
                            const char *value = std::getenv("TOL_BOOT_LOADING_MS");
                            const int parsed = value != nullptr ? std::atoi(value) : -1;
                            return parsed >= 0 ? parsed : 6000;
                        }());
                        static std::chrono::steady_clock::time_point sHoldUntil{};
                        const auto now = std::chrono::steady_clock::now();
                        if (sHoldUntil.time_since_epoch().count() == 0)
                            sHoldUntil = now + sLoadHold;
                        if (now < sHoldUntil)
                        {
                            std::this_thread::sleep_for(std::chrono::milliseconds(16));
                            continue;
                        }
                    }
                    if (!hostMovieOpen(s))
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(500));
                        continue;
                    }
                    s.started = true;
                    start = std::chrono::steady_clock::now();
                    std::fprintf(stderr, "[hostmovie] decode worker started (fps=%.2f)\n", s.fps);
                }
                const double rawElapsed =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                static const double sSpeed = [] {
                    const char *value = std::getenv("TOL_HOST_MOVIE_SPEED");
                    const double parsed = value != nullptr ? std::atof(value) : 1.0;
                    return parsed > 0.0 ? parsed : 1.0;
                }();
                const double elapsed = rawElapsed * sSpeed;
                const std::uint64_t target = static_cast<std::uint64_t>(elapsed * s.fps);
                // Release the guest boot loop before the film's last moment: the guest's own CRI decoder reaches
                // EOF a fraction of a second ahead of the wall-clock paced host decoder, and that is exactly when
                // it re-enters the unit-1 node (measured: [cardinit] mode=1 at t=106.46s, host EOF right after).
                if (s.durationSec > 1.0 && elapsed >= s.durationSec - 2.0)
                    gHostMovieEnded.store(true, std::memory_order_relaxed);
                // Once a second: content time vs wall clock, and how many frames were published. The publish
                // rate is the film's real update rate; decoding ahead of the target stops at the wall clock.
                static auto sLastLog = std::chrono::steady_clock::now();
                {
                    const auto now2 = std::chrono::steady_clock::now();
                    if (std::chrono::duration<double>(now2 - sLastLog).count() >= 1.0)
                    {
                        sLastLog = now2;
                        std::fprintf(stderr,
                                     "[hostmovie] t=%.2fs target=%llu decoded=%llu published=%llu active=%d\n",
                                     elapsed, static_cast<unsigned long long>(target),
                                     static_cast<unsigned long long>(s.framesDecoded),
                                     static_cast<unsigned long long>(s.published),
                                     gHostMovieActive.load(std::memory_order_relaxed) ? 1 : 0);
                        if (std::getenv("TOL_TRACE_MOVIE_CLOCK") != nullptr)
                        {
                            uint64_t guestVblank = 0u;
                            if (gTolRuntimeInstance != nullptr)
                            {
                                guestVblank = gTolRuntimeInstance->memory().gs().vsyncTick.load(
                                    std::memory_order_relaxed);
                            }
                            std::fprintf(stderr,
                                         "[movieclock] wall=%.2f content=%.2f guestVblank=%llu "
                                         "ipuCmds=%llu framesDecoded=%llu active=%d\n",
                                         rawElapsed, elapsed, static_cast<unsigned long long>(guestVblank),
                                         static_cast<unsigned long long>(ps2x::ipu::command_count()),
                                         static_cast<unsigned long long>(s.framesDecoded),
                                         gHostMovieActive.load(std::memory_order_relaxed) ? 1 : 0);
                        }
                    }
                }
                int budget = 240;
                while (!s.eof && s.framesDecoded < target && budget-- > 0)
                {
                    if (!hostMovieDecodeOne(s))
                        break;
                    ++s.framesDecoded;
                }
                if (s.eof)
                {
                    if (!s.cleared)
                    {
                        s.cleared = true;
                        tol_host_movie::clear();
                        gHostMovieActive.store(false, std::memory_order_relaxed);
                        gHostMovieEnded.store(true, std::memory_order_relaxed);
                        gHostMovieCleared.store(true, std::memory_order_relaxed);
                        std::fprintf(stderr, "[hostmovie] end of movie; returning to the guest renderer\n");
                    }
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(8));
            }
        }

        // Predicate the runtime's present loop calls while TOL_HOST_MOVIE is playing.
        static bool hostMovieActiveFn()
        {
            return gHostMovieActive.load(std::memory_order_relaxed);
        }

        // Runtime presenter hook: draw the newest host frame through the backend's movie path (no guest GS
        // state), so guest VU1/GS work cannot stall playback. Returns false when no frame is buffered yet.
        static bool hostMoviePresentFn()
        {
            if (!gHostMovieActive.load(std::memory_order_relaxed))
                return false;
            try
            {
                return tol_host_movie::present();
            }
            catch (...)
            {
                return false;
            }
        }

        // Starts the wall-clock decode worker once. Called from install and from the per-VBlank hook.
        static void hostMovieTick()
        {
            static bool sThreadStarted = false;
            if (sThreadStarted || !hostMovieEnabled())
                return;
            sThreadStarted = true;
            // Let the runtime present at host rate while the film is on screen.
            g_tolHostMovieActiveFn = &hostMovieActiveFn;
            g_tolHostMoviePresentFn = &hostMoviePresentFn;
            std::thread(hostMovieWorker).detach();
        }
    } // namespace
#endif // TOL_HAS_SDLGPU

    // TOL_MOVIE_PUMP_FRAME: drive the movie update 0x264AE8 from the scheduler's per-VBlank hook instead
    // of the 0x204ED0 wait node (which only runs once). TOL_MOVIE_NODE_FRAME additionally dispatches the
    // reference movie-phase node itself (0x206310(a0=0x63D890), vtable 0x3D47D0 slot +0xC) every frame,
    // which is what the reference scene loop does.
    void installMovieFramePump(PS2Runtime &runtime)
    {
        const bool moviePump = std::getenv("TOL_MOVIE_PUMP_FRAME") != nullptr;
        const bool appPump = std::getenv("TOL_APP_PUMP_FRAME") != nullptr;
        const bool hostMovie = hostMovieEnabled();
        if (!moviePump && !appPump && !hostMovie)
            return;
        const bool nodeEveryFrame = std::getenv("TOL_MOVIE_NODE_FRAME") != nullptr;
        static uint32_t sNodeFrame = 0u;
        static uint32_t sNodeCalls = 0u;
        static uint32_t sAppFrames = 0u;
        runtime.eeScheduler().setHostFrameCallback([&runtime, nodeEveryFrame, moviePump, appPump]() {
            uint8_t *rdram = runtime.memory().getRDRAM();
            R5900Context *ctx = &runtime.cpu();
#ifdef TOL_HAS_SDLGPU
            // TOL_HOST_MOVIE: decode/present the opening movie every VBlank, even while the guest is busy.
            hostMovieTick();
#endif
            if (moviePump)
                moviePumpBootstrap(runtime, rdram, ctx);
            const uint32_t pc = ctx->pc;
            const bool guestBusy = (pc >= 0x0012A000u && pc < 0x00134000u) ||
                                   (pc >= 0x001B0000u && pc < 0x001C0000u) ||
                                   (pc >= 0x0024C000u && pc < 0x00280000u) ||
                                   (pc >= 0x00300000u && pc < 0x00310000u);
            if (guestBusy)
                return;
            // TOL_APP_PUMP_FRAME: the guest's vblank event stubs (types 5/6 -> 0x1B7870/0x1B7888 ->
            // FUN_00259780) only fire twice in the port, so the app task loop (and with it the movie
            // subsystem update) stops. Queue the same entry the event would call, every 4th VBlank, and
            // never while the app code itself is on the PC.
            if (appPump)
            {
                const bool inApp = (pc >= 0x00259000u && pc < 0x0025A000u) ||
                                   (pc >= 0x00268000u && pc < 0x00269000u);
                if (!inApp && (++sAppFrames % 4u) == 0u)
                {
                    GuestInvocation app{};
                    app.kind = GuestInvocationKind::Interrupt;
                    app.context = *ctx;
                    app.context.pc = 0x00259780u;
                    SET_GPR_U32(&app.context, 4, 0x00B64A40u);
                    SET_GPR_U32(&app.context, 29, 0u);
                    SET_GPR_U32(&app.context, 31, 0u);
                    runtime.eeScheduler().queueInvocation(std::move(app));
                    static uint32_t sAppCalls = 0u;
                    if ((++sAppCalls % 50u) == 0u)
                        std::fprintf(stderr, "[appstate] app-loop pump #%u (pc=0x%08X)\n", sAppCalls, pc);
                    return;
                }
            }
            if (!moviePump)
                return;
            // Do not stack another update while the decoder is making progress: 0x12C2D8 runs a deep
            // call and each queued invocation adds a frame to the EE invocation stack. Only refill after
            // the IPU command counter has been still for a few frames (chunk finished).
            {
                static uint64_t sLastCmds = 0u;
                static uint32_t sIdleFrames = 0u;
                const uint64_t cmds = ps2x::ipu::command_count();
                if (cmds != sLastCmds)
                {
                    sLastCmds = cmds;
                    sIdleFrames = 0u;
                    return;
                }
                if (++sIdleFrames < 20u)
                    return;
                sIdleFrames = 0u;
            }
            if (nodeEveryFrame && gMovieLoaderBuilt)
            {
                // Alternate: reference movie node on even slots, movie update 0x264AE8 on odd ones.
                if ((++sNodeFrame & 1u) != 0u)
                {
                    GuestInvocation node{};
                    node.kind = GuestInvocationKind::Interrupt;
                    node.context = *ctx;
                    node.context.pc = 0x00206310u;
                    SET_GPR_U32(&node.context, 4, 0x0063D890u);
                    SET_GPR_U32(&node.context, 29, 0u);
                    SET_GPR_U32(&node.context, 31, 0u);
                    runtime.eeScheduler().queueInvocation(std::move(node));
                    if ((++sNodeCalls % 50u) == 0u)
                        std::fprintf(stderr, "[movie] node-frame dispatch #%u (pc=0x%08X)\n", sNodeCalls, pc);
                    return;
                }
            }
            if (gMovieObj < 0x00100000u || gMovieObj + 0x1C74u >= PS2_RAM_SIZE)
                return;
            static uint32_t sFrame = 0u;
            if (((++sFrame) & 1u) == 0u)
                return;
            GuestInvocation mv{};
            mv.kind = GuestInvocationKind::Interrupt;
            mv.context = *ctx;
            mv.context.pc = 0x00264AE8u;
            SET_GPR_U32(&mv.context, 4, gMovieObj);
            SET_GPR_U32(&mv.context, 29, 0u);
            SET_GPR_U32(&mv.context, 31, 0u);
            runtime.eeScheduler().queueInvocation(std::move(mv));
        });
#ifdef TOL_HAS_SDLGPU
        // TOL_HOST_MOVIE: start the wall-clock decode worker right away, so playback is not gated on the
        // guest VBlank rate (which is ~1/s during boot).
        if (hostMovie)
            hostMovieTick();
#endif
        std::fprintf(stderr, "[movie] per-frame pump installed (node=%d)\n", nodeEveryFrame ? 1 : 0);
    }

    // -----------------------------------------------------------------------------------------------
    // CARD INIT FIX (on by default, TOL_CARD_INIT_FIX=0 disables): the startup card node never runs its
    // vtable slot-8 init (FUN_00204200) in the port, so node+0x18 -- the buffer the card's compressed
    // data is decompressed into -- stays 0 and FUN_001f8530 decompresses to address 0x10. The reference
    // runs it from the entity walker (FUN_00151e90 -> *(tcb+0x1b0) -> slot 8) just before the slot-0xC
    // entry. Restoring the destination the reference uses lets the guest decompress its own card packet,
    // which is what writes TEX0_2 = PSMT8 512x512 (0x20074E0665323A80) and draws the panel. The heap
    // layout is identical between the two sides (descriptor/object addresses match), so the reference's
    // destination is valid here; measured: the packet lands byte-for-byte and the texture is 100% visible.
    PS2Runtime::RecompiledFunction gCardEntryPrev = nullptr;
    uint32_t gCardInitFixes = 0u;
    constexpr uint32_t kCardEntryPc = 0x00204240u;
    constexpr uint32_t kCardDataDest = 0x014E29E0u;

    void installCardInitFix(PS2Runtime &runtime)
    {
        const char *fixEnv = std::getenv("TOL_CARD_INIT_FIX");
        if (fixEnv != nullptr && fixEnv[0] == '0' && fixEnv[1] == '\0')
            return;
        PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(kCardEntryPc);
        if (prev == nullptr)
        {
            std::fprintf(stderr, "[cardinit] 0x%08X missing from the function table\n", kCardEntryPc);
            return;
        }
        gCardEntryPrev = prev;
        runtime.replaceFunction(kCardEntryPc, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
            const uint32_t node = GPR_U32(ctx, 4);
            if (node >= 0x00100000u && node + 0x1Cu < PS2_RAM_SIZE)
            {
                if (runtime->Load32(rdram, ctx, node + 0x18u) == 0u)
                {
                    runtime->Store32(rdram, ctx, node + 0x18u, kCardDataDest);
                    if (++gCardInitFixes <= 8u)
                    {
                        // Boot-loader bookkeeping: the real loader object/state address is captured by
                        // loaderLoopProbe (FUN_00204690's own argument); 0x63E3D0 is the app job.
                        const uint32_t stateAddr = gLoaderStateAddr.load(std::memory_order_relaxed);
                        const uint32_t loaderState = stateAddr != 0u ? runtime->Load32(rdram, ctx, stateAddr) : 0u;
                        const uint32_t appBusy = runtime->Load8(rdram, ctx, 0x0063E3D0u + 0x08u);
                        std::fprintf(stderr,
                                     "[cardinit] node=0x%08X mode=%u dest 0 -> 0x%08X stateAddr=0x%08X "
                                     "loaderState=%u appBusy=%u\n",
                                     node, runtime->Load32(rdram, ctx, node + 0x14u), kCardDataDest, stateAddr,
                                     loaderState, static_cast<unsigned>(appBusy));
                    }
                }
            }
            if (gCardEntryPrev != nullptr)
                gCardEntryPrev(rdram, ctx, runtime);
        });
        std::fprintf(stderr, "[cardinit] card entry wrapper installed (TOL_CARD_INIT_FIX)\n");
    }

    // -----------------------------------------------------------------------------------------------
    // CARD SPRITE SOURCE PROBE (TOL_TRACE_CARDSPR=1) - diagnostic only.
    //
    // The startup panel is drawn by the sprite quad routine FUN_00239d00 (sprite vtable [0x3d4ca0]+0x14),
    // which builds its packet from the *sprite* object: +0x14/+0x16 (top-left), +0x18/+0x1a (size),
    // +0x1c..+0x1f (RGBA) and +0x20 (texture object). The card node is 0x0063D890: +0x20 is the entity
    // (opacity at +0x5C, scale at +0x50..+0x5C) and +0x24 is the sprite. FUN_001ec150 (entity draw) reads
    // the VU0 macro colour register VF8, multiplies it by entity+0x50..+0x5C, calls the sprite draw, then
    // restores VF8 - so the drawn alpha is sprite_rgba.a * VF8.a. This probe prints both sides at the
    // draw, which says whether the stale 0x20/left pose is baked in the sprite fields or arrives in VF8.
    PS2Runtime::RecompiledFunction gCardSprPrev = nullptr;
    PS2Runtime::RecompiledFunction gCardEntDrawPrev = nullptr;
    uint32_t gCardSprLogs = 0u;
    uint32_t gCardEntDrawLogs = 0u;

    void cardSpriteProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_CARDSPR") != nullptr;
        if (sEnv && gCardSprLogs < 120u)
        {
            const uint32_t sprite = GPR_U32(ctx, 4);
            const uint32_t nodeSprite = runtime->Load32(rdram, ctx, 0x0063D890u + 0x24u);
            if (sprite == nodeSprite)
            {
                ++gCardSprLogs;
                const auto readF32 = [&](uint32_t address) {
                    const uint32_t bits = runtime->Load32(rdram, ctx, address);
                    float value = 0.0f;
                    std::memcpy(&value, &bits, 4u);
                    return value;
                };
                const uint32_t entity = runtime->Load32(rdram, ctx, 0x0063D890u + 0x20u);
                alignas(16) float vf8[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                std::memcpy(vf8, &ctx->vu0_vf[8], 16u);
                const uint32_t gfxCtx = runtime->Load32(rdram, ctx, GPR_U32(ctx, 28) + 0xFFFF85FCu);
                const uint32_t loader = gfxCtx >= 0x70000000u && gfxCtx < 0x70004000u
                                            ? runtime->Load32(rdram, ctx, gfxCtx + 0x1248u)
                                            : 0u;
                const uint32_t transform = gfxCtx >= 0x70000000u && gfxCtx < 0x70004000u
                                               ? runtime->Load32(rdram, ctx, gfxCtx + 0x124Cu)
                                               : 0u;
                const uint8_t *vu0 = runtime->memory().getVU0Data();
                uint32_t q0[4] = {}, q3[4] = {}, q7[4] = {}, q8[4] = {};
                if (vu0 != nullptr)
                {
                    std::memcpy(q0, vu0 + 0x00u, 16u);
                    std::memcpy(q3, vu0 + 0x30u, 16u);
                    std::memcpy(q7, vu0 + 0x70u, 16u);
                    std::memcpy(q8, vu0 + 0x80u, 16u);
                }
                std::fprintf(stderr,
                             "[cardspr] #%u spr=0x%08X xywh=%d,%d,%d,%d rgba=%u,%u,%u,%u tex=0x%08X "
                             "u=%u,%u,%u,%u | ent=0x%08X pos=(%.2f,%.2f,%.2f,%.2f) "
                             "scale=(%.3f,%.3f,%.3f) op=%.3f | gfx=0x%08X loader=0x%08X xform=0x%08X | "
                             "q0=%08X,%08X,%08X,%08X q3=%08X,%08X,%08X,%08X q7=%08X,%08X,%08X,%08X "
                             "q8=%08X,%08X,%08X,%08X\n",
                             gCardSprLogs, sprite,
                             static_cast<int32_t>(runtime->Load16(rdram, ctx, sprite + 0x14u)),
                             static_cast<int32_t>(runtime->Load16(rdram, ctx, sprite + 0x16u)),
                             static_cast<int32_t>(runtime->Load16(rdram, ctx, sprite + 0x18u)),
                             static_cast<int32_t>(runtime->Load16(rdram, ctx, sprite + 0x1au)),
                             runtime->Load8(rdram, ctx, sprite + 0x1cu), runtime->Load8(rdram, ctx, sprite + 0x1du),
                             runtime->Load8(rdram, ctx, sprite + 0x1eu), runtime->Load8(rdram, ctx, sprite + 0x1fu),
                             runtime->Load32(rdram, ctx, sprite + 0x20u),
                             runtime->Load32(rdram, ctx, sprite + 0x24u), runtime->Load32(rdram, ctx, sprite + 0x28u),
                             runtime->Load32(rdram, ctx, sprite + 0x2cu), runtime->Load32(rdram, ctx, sprite + 0x30u),
                             entity,
                             readF32(entity + 0x40u), readF32(entity + 0x44u), readF32(entity + 0x48u),
                             readF32(entity + 0x4cu), readF32(entity + 0x50u), readF32(entity + 0x54u),
                             readF32(entity + 0x58u), readF32(entity + 0x5cu),
                             gfxCtx, loader, transform,
                             q0[0], q0[1], q0[2], q0[3], q3[0], q3[1], q3[2], q3[3],
                             q7[0], q7[1], q7[2], q7[3], q8[0], q8[1], q8[2], q8[3]);
                (void)vf8;
            }
        }
        if (gCardSprPrev != nullptr)
            gCardSprPrev(rdram, ctx, runtime);
    }

    void cardEntityDrawProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_CARDSPR") != nullptr;
        if (sEnv && gCardEntDrawLogs < 120u)
        {
            const uint32_t entity = GPR_U32(ctx, 4);
            const uint32_t nodeEntity = runtime->Load32(rdram, ctx, 0x0063D890u + 0x20u);
            if (entity == nodeEntity)
            {
                ++gCardEntDrawLogs;
                const auto readF32 = [&](uint32_t address) {
                    const uint32_t bits = runtime->Load32(rdram, ctx, address);
                    float value = 0.0f;
                    std::memcpy(&value, &bits, 4u);
                    return value;
                };
                alignas(16) float vf8[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                std::memcpy(vf8, &ctx->vu0_vf[8], 16u);
                std::fprintf(stderr,
                             "[cardent] #%u ent=0x%08X pos=(%.2f,%.2f,%.2f,%.2f) scale=(%.3f,%.3f,%.3f) "
                             "op=%.3f flags=0x%04X | vf8=(%.3f,%.3f,%.3f,%.3f) sprite=0x%08X\n",
                             gCardEntDrawLogs, entity, readF32(entity + 0x40u), readF32(entity + 0x44u),
                             readF32(entity + 0x48u), readF32(entity + 0x4cu), readF32(entity + 0x50u),
                             readF32(entity + 0x54u), readF32(entity + 0x58u), readF32(entity + 0x5cu),
                             runtime->Load16(rdram, ctx, entity + 0x6eu),
                             vf8[0], vf8[1], vf8[2], vf8[3],
                             runtime->Load32(rdram, ctx, entity + 0x68u));
                if ((gCardEntDrawLogs <= 4u) || (gCardEntDrawLogs % 10u) == 0u)
                {
                    std::fprintf(stderr, "[cardmtx] #%u", gCardEntDrawLogs);
                    for (uint32_t offset = 0x10u; offset < 0x50u; offset += 4u)
                        std::fprintf(stderr, " %g", readF32(entity + offset));
                    std::fprintf(stderr, " | node:");
                    for (uint32_t offset = 0x00u; offset < 0x40u; offset += 4u)
                        std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, 0x0063D890u + offset));
                    std::fprintf(stderr, "\n");
                }
            }
        }
        if (gCardEntDrawPrev != nullptr)
            gCardEntDrawPrev(rdram, ctx, runtime);
    }

    void installCardSpriteProbe(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_TRACE_CARDSPR") == nullptr)
            return;
        PS2Runtime::RecompiledFunction spr = runtime.lookupFunction(0x00239D00u);
        if (spr != nullptr)
        {
            gCardSprPrev = spr;
            runtime.replaceFunction(0x00239D00u, &cardSpriteProbe);
            std::fprintf(stderr, "[cardspr] probe installed on 0x00239D00\n");
        }
        PS2Runtime::RecompiledFunction ent = runtime.lookupFunction(0x001EC150u);
        if (ent != nullptr)
        {
            gCardEntDrawPrev = ent;
            runtime.replaceFunction(0x001EC150u, &cardEntityDrawProbe);
            std::fprintf(stderr, "[cardspr] probe installed on 0x001EC150\n");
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
        static const bool env = std::getenv("TOL_TRACE_TITLEENT") != nullptr;
        if (env && gHostMovieEnded.load(std::memory_order_relaxed) && gTitleEntSeenCount < 96u)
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
        static const bool env = std::getenv("TOL_TRACE_TITLEENT") != nullptr;
        if (env && gHostMovieEnded.load(std::memory_order_relaxed))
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
                                     runtime->Load8(rdram, ctx, spr + 0x1cu), runtime->Load8(rdram, ctx, spr + 0x1du),
                                     runtime->Load8(rdram, ctx, spr + 0x1eu), runtime->Load8(rdram, ctx, spr + 0x1fu), tex,
                                     runtime->Load32(rdram, ctx, spr + 0x24u), runtime->Load32(rdram, ctx, spr + 0x28u),
                                     runtime->Load32(rdram, ctx, spr + 0x2cu), runtime->Load32(rdram, ctx, spr + 0x30u));
                    }
                }
            }
        }
        if (gTitleSprPrev != nullptr)
            gTitleSprPrev(rdram, ctx, runtime);
    }

    void installTitleEntityProbe(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_TRACE_TITLEENT") == nullptr)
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

    // TOL_APP_UNLOCK=1 (diagnostic): FUN_00259AD8 returns the global app transition state at 0x3B9A24.
    // FUN_00259A98 mirrors a task field into it around a transition; in the port it is still 1 after the
    // cards, so FUN_00259848 skips every app step (`FUN_00268570` is never entered) and the movie node
    // never runs. Forcing the getter to 0 lets the per-frame app loop proceed so the downstream chain
    // (FUN_00268570 -> FUN_0026DD48(2) -> 0x261C10 -> movie decode) can be observed.
    PS2Runtime::RecompiledFunction gAppStatePrev = nullptr;
    void appStateUnlockProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gAppStatePrev != nullptr)
            gAppStatePrev(rdram, ctx, runtime);
        if (std::getenv("TOL_APP_UNLOCK") != nullptr)
            SET_GPR_U32(ctx, 2, 0u);
    }
    void installAppUnlock(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_APP_UNLOCK") == nullptr)
            return;
        PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(0x00259AD8u);
        if (prev == nullptr)
        {
            std::fprintf(stderr, "[appunlock] 0x00259AD8 missing from the function table\n");
            return;
        }
        gAppStatePrev = prev;
        runtime.replaceFunction(0x00259AD8u, &appStateUnlockProbe);
        std::fprintf(stderr, "[appunlock] 0x00259AD8 forced to 0 (TOL_APP_UNLOCK)\n");
    }

    // TOL_APP_FORCE_STATE=1 (diagnostic, needs TOL_APP_UNLOCK): FUN_00268570 dispatches the per-frame
    // subsystems (FUN_00268688 -> FUN_002686B0 -> FUN_0026DD48(app,2), which is the movie update) only for
    // app state 2..4 (`*(app+0x48)`). The port sits in state 1, so the movie subsystem is never stepped.
    PS2Runtime::RecompiledFunction gAppFramePrev = nullptr;
    void appFrameStateProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (std::getenv("TOL_APP_FORCE_STATE") != nullptr)
        {
            const uint32_t app = GPR_U32(ctx, 4);
            if (app >= 0x00100000u && app + 0x4Cu < PS2_RAM_SIZE)
            {
                // The failed init leaves 0x3BB28C empty; FUN_00268458 then returns 1 and the registered
                // vblank app loop (0x259480) stops after two passes. Register the live app so the loop
                // continues and the movie subsystem is stepped every frame.
                if (runtime->Load32(rdram, ctx, 0x003BB28Cu) == 0u)
                {
                    runtime->Store32(rdram, ctx, 0x003BB28Cu, app);
                    static uint32_t sRegistered = 0u;
                    if (++sRegistered <= 8u)
                        std::fprintf(stderr, "[appstate] registered app=0x%08X at 0x3BB28C\n", app);
                }
                const uint32_t state = runtime->Load32(rdram, ctx, app + 0x48u);
                if (state == 1u)
                {
                    runtime->Store32(rdram, ctx, app + 0x48u, 2u);
                    static uint32_t sForced = 0u;
                    if (++sForced <= 8u)
                        std::fprintf(stderr, "[appstate] app=0x%08X state 1 -> 2 (pending=%u)\n", app,
                                     runtime->Load32(rdram, ctx, app + 0x44u));
                }
                // FUN_0026B6E8(app,5) gates the movie subsystem update (FUN_00261C10). The reference's
                // stream setup leaves app+0x9B4 = 1; the port's init dispatch never runs, so it is 0.
                if (std::getenv("TOL_APP_SET_READY") != nullptr &&
                    runtime->Load32(rdram, ctx, app + 0x9B4u) == 0u)
                {
                    runtime->Store32(rdram, ctx, app + 0x9B4u, 1u);
                    static uint32_t sReady = 0u;
                    if (++sReady <= 8u)
                        std::fprintf(stderr, "[appstate] app=0x%08X +0x9B4 0 -> 1\n", app);
                }
            }
        }
        if (gAppFramePrev != nullptr)
            gAppFramePrev(rdram, ctx, runtime);
    }
    void installAppFrameState(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_APP_FORCE_STATE") == nullptr)
            return;
        PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(0x00268570u);
        if (prev == nullptr)
        {
            std::fprintf(stderr, "[appstate] 0x00268570 missing from the function table\n");
            return;
        }
        gAppFramePrev = prev;
        runtime.replaceFunction(0x00268570u, &appFrameStateProbe);
        std::fprintf(stderr, "[appstate] 0x00268570 state-1 promotion installed\n");
    }

    // TOL_APP_INIT_OK=1 (diagnostic): FUN_00269578 (app create) registers the app only when FUN_00269958
    // (init dispatch, method 3) returns 0. One subsystem init returns nonzero in the port and the app is
    // never registered (0x3BB28C stays 0, so FUN_00268458 stops the per-frame loop after two passes).
    // This forces the init call to report success so the registration happens; the subsystems that did
    // run keep their effects (including the CRI stream open).
    PS2Runtime::RecompiledFunction gAppInitPrev = nullptr;
    void appInitProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gAppInitPrev != nullptr)
            gAppInitPrev(rdram, ctx, runtime);
        if (std::getenv("TOL_APP_INIT_OK") != nullptr)
        {
            static uint32_t sForced = 0u;
            if (++sForced <= 8u)
                std::fprintf(stderr, "[appinit] 0x269958 forced success (was v0=0x%08X)\n",
                             GPR_U32(ctx, 2));
            SET_GPR_U32(ctx, 2, 0u);
        }
    }
    void installAppInitOk(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_APP_INIT_OK") == nullptr)
            return;
        PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(0x00269958u);
        if (prev == nullptr)
        {
            std::fprintf(stderr, "[appinit] 0x00269958 missing from the function table\n");
            return;
        }
        gAppInitPrev = prev;
        runtime.replaceFunction(0x00269958u, &appInitProbe);
        std::fprintf(stderr, "[appinit] 0x00269958 success-forcing installed\n");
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
        static const bool sEnv = std::getenv("TOL_TRACE_TITLESCR") != nullptr;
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
        if (std::getenv("TOL_TRACE_TITLESCR") == nullptr)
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

    // TASK/FADE PROBES (TOL_TRACE_TASK=1) - diagnostic only.
    // The loader waits on the current task: 0x2048A8 { FUN_0015231C(); } while (FUN_001521C0(FUN_00152160())
    // .+0x1f0 == 1). FUN_00152160 returns the running task object and +0x1f0 is its state byte (1 = running,
    // cleared by FUN_00151E90 at 0x151F18 when the task function returns). FUN_00204ED0 is the node's fade step.
    PS2Runtime::RecompiledFunction gTaskPrev = nullptr;
    PS2Runtime::RecompiledFunction gFadePrev = nullptr;
    uint32_t gTaskCalls = 0u;
    uint32_t gFadeCalls = 0u;

    void taskProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gTaskPrev != nullptr)
            gTaskPrev(rdram, ctx, runtime);
        static const bool sEnv = std::getenv("TOL_TRACE_TASK") != nullptr;
        if (!sEnv)
            return;
        const uint32_t calls = ++gTaskCalls;
        if (calls % 200u != 0u)
            return;
        const uint32_t task = GPR_U32(ctx, 2);
        if (task >= 0x00100000u && task + 0x210u < PS2_RAM_SIZE)
        {
            std::fprintf(stderr,
                         "[task] #%u task=0x%08X state=%u b1f1=%u b1f2=%u w1f4=0x%08X w1f8=0x%08X\n", calls, task,
                         runtime->Load8(rdram, ctx, task + 0x1F0u), runtime->Load8(rdram, ctx, task + 0x1F1u),
                         runtime->Load8(rdram, ctx, task + 0x1F2u), runtime->Load32(rdram, ctx, task + 0x1F4u),
                         runtime->Load32(rdram, ctx, task + 0x1F8u));
        }
    }

    void fadeProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (gFadePrev != nullptr)
            gFadePrev(rdram, ctx, runtime);
        static const bool sEnv = std::getenv("TOL_TRACE_TASK") != nullptr;
        if (!sEnv)
            return;
        const uint32_t calls = ++gFadeCalls;
        if (calls % 200u != 0u)
            return;
        const uint32_t state = GPR_U32(ctx, 4);
        std::fprintf(stderr, "[fade] #%u state=0x%08X v0=%u filmEnded=%d\n", calls, state, GPR_U32(ctx, 2),
                     g_tolFilmEndedFn != nullptr && g_tolFilmEndedFn() ? 1 : 0);
    }

    void installTaskProbes(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_TRACE_TASK") == nullptr)
            return;
        if (PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(0x00152160u))
        {
            gTaskPrev = prev;
            runtime.replaceFunction(0x00152160u, &taskProbe);
        }
        if (PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(0x00204ED0u))
        {
            gFadePrev = prev;
            runtime.replaceFunction(0x00204ED0u, &fadeProbe);
        }
        std::fprintf(stderr, "[task] probes installed (0x00152160 / 0x00204ED0)\n");
    }

    // COROUTINE SWITCH PROBES (TOL_TRACE_CORO=1) - diagnostic only.
    // 0x15231C is the yield: it builds the current task's context pointer from
    //   0x49F590 + (*(0x3DFFB1A0) * *(0x3DFFB1B0) + *(0x3DFFB1C0))   (a pointer slot)
    // saves all GPRs/FPRs there, sets +0x1AC = 1 and returns to the dispatcher.
    // 0x152200 is the resume: it restores the registers and jumps to *(ctx+0x1B4), after stashing ra at +0x1A8.
    // Printing on change gives the exact save/resume pc sequence of each task.
    PS2Runtime::RecompiledFunction gCoSavePrev = nullptr;
    PS2Runtime::RecompiledFunction gCoResumePrev = nullptr;
    uint32_t gCoSaves = 0u, gCoResumes = 0u, gCoSaveLogs = 0u, gCoResumeLogs = 0u;
    uint32_t gCoLastSaveKey = 0u, gCoLastResumeKey = 0u;

    uint32_t coroContext(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t t1 = runtime->Load32(rdram, ctx, 0x003DB1A0u);
        const uint32_t t2 = runtime->Load32(rdram, ctx, 0x003DB1B0u);
        const uint32_t t3 = runtime->Load32(rdram, ctx, 0x003DB1C0u);
        const uint32_t slot = 0x0048F590u + t1 * t2 + t3;
        if (slot < 0x00100000u || slot + 4u >= PS2_RAM_SIZE)
            return 0u;
        return runtime->Load32(rdram, ctx, slot);
    }

    void coroSaveProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_CORO") != nullptr;
        const bool filmEnded = g_tolFilmEndedFn != nullptr && g_tolFilmEndedFn();
        if (sEnv && filmEnded)
        {
            const uint32_t calls = ++gCoSaves;
            const uint32_t task = coroContext(rdram, ctx, runtime);
            if (gCoSaveLogs < 400u)
            {
                ++gCoSaveLogs;
                std::fprintf(stderr,
                             "[coro] yield #%u task=0x%08X cont=0x%08X sp=0x%08X id=0x%08X state=%u in=%u "
                             "pad=0x%08X\n",
                             calls, task, GPR_U32(ctx, 31), GPR_U32(ctx, 29),
                             task >= 0x00100000u && task + 0x210u < PS2_RAM_SIZE
                                 ? runtime->Load32(rdram, ctx, task + 0x200u)
                                 : 0u,
                             task >= 0x00100000u && task + 0x210u < PS2_RAM_SIZE
                                 ? runtime->Load8(rdram, ctx, task + 0x1F0u)
                                 : 0u,
                             task >= 0x00100000u && task + 0x210u < PS2_RAM_SIZE
                                 ? runtime->Load8(rdram, ctx, task + 0x1F2u)
                                 : 0u,
                             runtime->Load32(rdram, ctx, 0x00496AD0u));
            }
        }
        if (gCoSavePrev != nullptr)
            gCoSavePrev(rdram, ctx, runtime);
    }

    void coroResumeProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = std::getenv("TOL_TRACE_CORO") != nullptr;
        const bool filmEnded = g_tolFilmEndedFn != nullptr && g_tolFilmEndedFn();
        if (sEnv && filmEnded)
        {
            const uint32_t calls = ++gCoResumes;
            const uint32_t task = coroContext(rdram, ctx, runtime);
            const uint32_t target =
                task >= 0x00100000u && task + 0x1C0u < PS2_RAM_SIZE ? runtime->Load32(rdram, ctx, task + 0x1B4u) : 0u;
            if (gCoResumeLogs < 400u)
            {
                ++gCoResumeLogs;
                std::fprintf(stderr,
                             "[coro] resume #%u task=0x%08X target=0x%08X savedRa=0x%08X state=%u id=0x%08X\n", calls,
                             task, target,
                             task >= 0x00100000u && task + 0x1C0u < PS2_RAM_SIZE
                                 ? runtime->Load32(rdram, ctx, task + 0x1A8u)
                                 : 0u,
                             task >= 0x00100000u && task + 0x210u < PS2_RAM_SIZE
                                 ? runtime->Load8(rdram, ctx, task + 0x1F0u)
                                 : 0u,
                             task >= 0x00100000u && task + 0x210u < PS2_RAM_SIZE
                                 ? runtime->Load32(rdram, ctx, task + 0x200u)
                                 : 0u);
            }
        }
        if (gCoResumePrev != nullptr)
            gCoResumePrev(rdram, ctx, runtime);
    }

    void installCoroProbes(PS2Runtime &runtime)
    {
        if (std::getenv("TOL_TRACE_CORO") == nullptr)
            return;
        if (PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(0x0015231Cu))
        {
            gCoSavePrev = prev;
            runtime.replaceFunction(0x0015231Cu, &coroSaveProbe);
        }
        if (PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(0x00152200u))
        {
            gCoResumePrev = prev;
            runtime.replaceFunction(0x00152200u, &coroResumeProbe);
        }
        std::fprintf(stderr, "[coro] probes installed (0x0015231C save / 0x00152200 resume)\n");
    }

    void installOverrides(PS2Runtime &runtime)
    {
        // 0x0011F400 was overridden here as a "SIF command issuer". That reading was wrong: the registers it
        // touches (0x10001000 / 0x10001010 / 0x10001020) are EE Timer 2's COUNT / MODE / TARGET, per the
        // hardware map (PCSX2 Hw.h: RCNT2_COUNT 0x10001000, RCNT2_MODE 0x10001010, RCNT2_TARGET 0x10001020),
        // not SIF MSCOM/SMCOM/MSFLG. The routine is a timer-driven poll, and the stub below wrote timer
        // registers with made-up values, corrupting the guest's sense of time.
        //
        // It is disabled rather than deleted: the same module is where real overrides belong once they are
        // understood, and this note is the reason the previous attempt must not be reinstated as-is.
        // The tick-loop probe wraps rather than replaces: it dumps the dispatcher's queue and then runs the real
        // recompiled body, so nothing about guest behaviour changes while the queue is being observed.
        installPcProbes(runtime);
        installCardInitFix(runtime);
        installTitleScreenProbe(runtime);
        installTaskProbes(runtime);
        installCoroProbes(runtime);
        installCardSpriteProbe(runtime);
        installTitleEntityProbe(runtime);
        installAppUnlock(runtime);
        installAppFrameState(runtime);
        installAppInitOk(runtime);
        installSifRpcOverrides(runtime);
        installCriEndFunctionFix(runtime);
        installMovieFramePump(runtime);
        // 0x3059B0: the child step is an interior entry with no switch case (see childStepEntryFix).
        installChildStepEntryFix(runtime);
        installXferProbes(runtime);
        // installXferStartFix is deliberately NOT called: wrapping 0x00196DB0 perturbs the submit path
        // (41 submits -> 2) even when the wrapper only observes. See HANDOFF ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¾Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¾ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¦ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¾Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€šÃ‚Â¦ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬ÃƒÂ¢Ã¢â‚¬Å¾Ã‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â¦ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Â¦Ãƒâ€šÃ‚Â¡ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã†â€™ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â§0o.
        installDrainProbe(runtime);
        installFrameStartFix(runtime);
        installSpinRelease(runtime);
        installScriptThreadProbes(runtime);
        // TOL_PUMP_PRIO4: mirror priority 4 after every other priority pump (see priorityPump4Mirror).
        // TOL_STALL_DUMP: time the microkernel run loop body (see greenPumpBodyProbe).
        installGreenPumpBodyProbe(runtime);
        installJobStepReturnProbe(runtime);
        installAdxLifecycleProbe(runtime);
        installCreateThreadProbe(runtime);
        installBootTrace(runtime);
        installGsHistoryProbe(runtime);

        // Function-table gap: 0x139690 is a shared clamp-setter epilogue
        // (`jr ra; sw a0, -0x7b44(gp)`) reached by a `j 0x139690` tail jump from
        // FUN_00139ca0. Ghidra folded it into its callers, so the dense table has
        // a null slot here (indices 0x139684..0x13969c are all gaps). The sound
        // init's clamp helper tail-jumps here, the jump target is reported missing,
        // and the runtime then spins on the missing-PC stub forever, which is why
        // the first frame never finishes and the screen stays on NOW LOADING.
        // Re-express the two instructions natively rather than regenerating the
        // whole corpus for one 8-byte setter.
        runtime.replaceFunction(0x00139690u,
                                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                    const uint32_t gp = GPR_U32(ctx, 28);
                                    WRITE32(gp - 0x7b44u, GPR_U32(ctx, 4));
                                    ctx->pc = GPR_U32(ctx, 31);
                                });

        // Function-table interior gap: 0x165220 is the loader job thread's step entry (TCB+0x1B4). The row
        // entry_00165210 has a table slot for every 4 bytes but switch cases only for its call continuations,
        // so dispatching at 0x165220 ran the row's entry tail (vtable+0x08) instead of the step (vtable+0x0C).
        // See taskStepEntryFix for the full reasoning.
        if (runtime.lookupFunction(0x00165220u) != nullptr)
            runtime.replaceFunction(0x00165220u, &taskStepEntryFix);

        // Interior entry points of merged rows that are empty destructors (see returnToRa).
        for (uint32_t pc : {0x00231E80u, 0x00231E90u, 0x00231EA0u})
        {
            if (runtime.lookupFunction(pc) != nullptr)
                runtime.replaceFunction(pc, &returnToRa);
        }

        // 0x205F80: one-instruction accessor merged into the previous function's epilogue row (see
        // readByteOffset8Fix). Its vtable slot is real, so run the accessor instead of the epilogue.
        if (runtime.lookupFunction(0x00205F80u) != nullptr)
            runtime.replaceFunction(0x00205F80u, &readByteOffset8Fix);
        // 0x205F90: virtual-call thunk swallowed by the same row (see vtableOffset1CThunkFix).
        if (runtime.lookupFunction(0x00205F90u) != nullptr)
            runtime.replaceFunction(0x00205F90u, &vtableOffset1CThunkFix);
        // 0x205FA0: child-release/clear-fields function swallowed by the same row (see objectResetFix).
        if (runtime.lookupFunction(0x00205FA0u) != nullptr)
            runtime.replaceFunction(0x00205FA0u, &objectResetFix);

        // 0x1B18F0: a 39-entry table scan (stride 0x38 at 0x3AC728) whose only callee, 0x1B18E8, is an empty
        // `jr $ra` stub, so the row's entire effect is reading that table - the faithful re-expression is "return
        // to $ra". It is also the row that killed the main thread: the scheduler resumed at its loop head
        // 0x1B1910 with a live loop state ($s0/$s1 at iteration 37 of 39) on a frame whose saved `$ra` slot held
        // 1, so the epilogue returned to pc 1 and the thread went dormant. The [loop1910]/[parkbail] traces show
        // the frame is the function's own (its +0/+8 slots hold the caller's $s0/$s1 from 0x1A9A3C), which means
        // the prologue had run with a stale `$ra` register - i.e. the value came from the unwound resume, not
        // from the caller. Overriding every slot removes the death without changing any observable behaviour.
        for (uint32_t pc = 0x001B18F0u; pc < 0x001B1960u; pc += 4u)
        {
            if (runtime.lookupFunction(pc) != nullptr)
                runtime.replaceFunction(pc, &returnToRa);
        }

        // Loader job chain (see jobObjProbe): the app job's sub-object updates through vtable+0x38, and sampling it
        // is what says whether the phase it is waiting on ever advances.
        {
            PS2Runtime::RecompiledFunction jobObjFn = runtime.lookupFunction(0x00365630u);
            if (jobObjFn != nullptr)
            {
                gJobObjPrev = jobObjFn;
                runtime.replaceFunction(0x00365630u, &jobObjProbe);
            }
        }

        // Job-table writers (see jobTablePokeProbe): the measured producer of entry 0 in a working run is
        // FUN_002DEF60 called from the frame update at 0x165F3C, and FUN_002E1D30 is the row that writes
        // entry->status plus entry+6 (nothing calls it directly; it is the tail of FUN_002E1A40).
        {
            PS2Runtime::RecompiledFunction pokeFn = runtime.lookupFunction(0x002DEF60u);
            if (pokeFn != nullptr)
            {
                gJobPokePrev = pokeFn;
                runtime.replaceFunction(0x002DEF60u, &jobTablePokeProbe);
            }
        }
        {
            PS2Runtime::RecompiledFunction tailFn = runtime.lookupFunction(0x002E1D30u);
            if (tailFn != nullptr)
            {
                gJobTailPrev = tailFn;
                runtime.replaceFunction(0x002E1D30u, &jobTableTailProbe);
            }
        }

        // Bit-1 producer (see jobTableRefProbe): the test-and-set leaf behind the whole 0x2E1Fxx wrapper family.
        {
            PS2Runtime::RecompiledFunction refFn = runtime.lookupFunction(0x002E07D0u);
            if (refFn != nullptr)
            {
                gJobRefPrev = refFn;
                runtime.replaceFunction(0x002E07D0u, &jobTableRefProbe);
            }
        }
        // entry+6 producer (see jobTableSlot6Probe) - the field phase 1 actually consumes.
        {
            PS2Runtime::RecompiledFunction slot6Fn = runtime.lookupFunction(0x002DF6D0u);
            if (slot6Fn != nullptr)
            {
                gJobSlot6Prev = slot6Fn;
                runtime.replaceFunction(0x002DF6D0u, &jobTableSlot6Probe);
            }
        }

        // Frame / context ordering trace (TOL_TRACE_ORDER): per-frame update, the two guest TCB entries, the
        // submit row, the reader thunk, plus the claim event emitted from jobTableRefProbe.
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x00165E70u);
            if (fn != nullptr)
            {
                gOrdFramePrev = fn;
                runtime.replaceFunction(0x00165E70u, &orderFrameProbe);
            }
        }
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x00164F40u);
            if (fn != nullptr)
            {
                gOrdDaemonPrev = fn;
                runtime.replaceFunction(0x00164F40u, &orderDaemonProbe);
            }
        }
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x00165210u);
            if (fn != nullptr)
            {
                gOrdAppJobPrev = fn;
                runtime.replaceFunction(0x00165210u, &orderAppJobProbe);
            }
        }
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x002E09E0u);
            if (fn != nullptr)
            {
                gOrdSubmitPrev = fn;
                runtime.replaceFunction(0x002E09E0u, &orderSubmitProbe);
            }
        }
        {
            // 0x2E1EF0 is the tail-jump thunk the phase machine actually calls; 0x2E0820 itself is reached by a
            // direct C++ call inside it, so only the thunk is observable from the dispatch table.
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x002E1EF0u);
            if (fn != nullptr)
            {
                gOrdReadPrev = fn;
                runtime.replaceFunction(0x002E1EF0u, &orderReadProbe);
            }
        }

        // Dispatcher progression (see the FUN_00151E90 comment): iteration top, service A, service B.
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x0015243Cu);
            if (fn != nullptr)
            {
                gOrdIterPrev = fn;
                runtime.replaceFunction(0x0015243Cu, &orderIterProbe);
            }
        }
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x00152200u);
            if (fn != nullptr)
            {
                gOrdDispAPrev = fn;
                runtime.replaceFunction(0x00152200u, &orderDispAProbe);
            }
        }
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x0015253Cu);
            if (fn != nullptr)
            {
                gOrdDispBPrev = fn;
                runtime.replaceFunction(0x0015253Cu, &orderDispBProbe);
            }
        }

        // Resume test: the park loop's yield (0x15231C, called from 0x3661D4) and the app-job step entry.
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x0015231Cu);
            std::fprintf(stderr, "[install] lookupFunction(0x15231C) = %s\n", fn != nullptr ? "ok" : "NULL");
            if (fn != nullptr)
            {
                gOrdYieldPrev = fn;
                runtime.replaceFunction(0x0015231Cu, &orderYieldProbe);
            }
        }
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x00366090u);
            if (fn != nullptr)
            {
                gOrdParkPrev = fn;
                runtime.replaceFunction(0x00366090u, &orderParkProbe);
            }
        }

        // The claim gate: the child's vtable[0x10] method. NOTE: 0x3059B0 is now installed by
        // installChildStepEntryFix (it is an interior entry with no switch case in its row), so the probe that
        // used to wrap it here would be shadowed - and its earlier reading ("ret=0x63EB00 = success") was in fact
        // the *wrong* method's return. The fix logs [childstep] itself under TOL_TRACE_ORDER.
        {
            // Intentionally not wrapping 0x3059B0 here: installChildStepEntryFix owns that slot (see above).
        }

        // Reserver / orchestrator trace (see orderRescProbe).
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x003211C0u);
            if (fn != nullptr)
            {
                gOrdRescPrev = fn;
                runtime.replaceFunction(0x003211C0u, &orderRescProbe);
            }
        }
        // The orchestrator's step (see orderOrchProbe): its +0x7C state decides whether case 3 (the reserver)
        // is ever reached, i.e. whether the app object ever gets a child at +4 again.
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x00320D50u);
            if (fn != nullptr)
            {
                gOrdOrchPrev = fn;
                runtime.replaceFunction(0x00320D50u, &orderOrchProbe);
            }
        }
        // The task tree leaf's step (see leafStepProbe): its a1 is the successor it publishes into leaf+4.
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x00301B00u);
            if (fn != nullptr)
            {
                gLeafStepPrev = fn;
                runtime.replaceFunction(0x00301B00u, &leafStepProbe);
            }
        }
        // The app's outer state 4 (see state4Probe).
        installState4Probe(runtime);
        // App-cell outer state transitions + the loader's still-loading flag (see appStepProbe).
        installAppStepProbe(runtime);
        // The boot loader's "TTL LOOP" state word, captured from its own argument (see loaderLoopProbe).
        installLoaderLoopProbe(runtime);
        // Service dispatcher slot 6 (the graphics/title thread's work gate) - see svc6Probe.
        installSvc6Probe(runtime);
        // The stream/movie service body and its per-entry walk - see streamSvcProbe (TOL_TRACE_TITLE).
        installStreamSvcProbe(runtime);
        // The per-entry work and the object-side gate - see streamWorkProbe (TOL_TRACE_TITLE).
        installStreamWorkProbe(runtime);
        // Post-film crash: FUN_001A35F0's epilogue returning through the clobbered top-of-stack $ra slot.
        installMovieStreamReturnFix(runtime);
        // CRI/DVD service pump epilogue rows: same clobbered saved-$ra class at the 0x198260 frame.
        installCriPumpEpilogueFix(runtime);
        // The main thread's fatal tail-jump epilogue (see retChainEntryProbe).
        installRetChainProbes(runtime);
        // The movie-phase loop object/vtable (see movieLoopProbe). Env: TOL_TRACE_MOVIE.
        installMovieProbe(runtime);
        // The loader thread's per-unit step (see loaderStepProbe) - the real invoker of the app job.
        installLoaderStepProbe(runtime);
        // Who sets the app object's busy byte (see busyWriterProbeImpl).
        installBusyWriterProbes(runtime);
        // The scene fade: entry/exit, its wait condition, and the alpha (see fadeProbe).
        installFadeProbes(runtime);
        // The guest's cooperative yield (0x15231C) and the post-fade wait it parks in (0x2043F0) - see yieldProbe.
        installYieldProbes(runtime);
        // GS interrupt handler cost (see gsIsrProbe).
        installGsIsrProbe(runtime);
        // The 0x3498xx-0x349Dxx queue walk that consumes the guest (see queueWalkProbe).
        installQueueProbes(runtime);
        // The sprite VU0 macro register loader (see spriteVu0Load11).
        installSpriteVu0Loaders(runtime);
        // Hardware/BIOS-provided VU0 data memory. The sprite transform at 0x15CCB0 takes its matrix and
        // scale vectors from VU0 data memory (loaded by 0x15CB70 with `vlqi`), and nothing in the game's
        // EE code writes that memory - measured: no EE store, no VIF0 DMA, no 0x1100xxxx reference
        // anywhere (session 199.13/199.14). The reference image is therefore captured from PCSX2 at the
        // logo-card flush and loaded here. Kept as a file so no game data lives in the source tree.
        if (const char *seedPath = std::getenv("TOL_VU0_SEED"))
        {
            if (std::FILE *fp = std::fopen(seedPath, "rb"))
            {
                uint8_t *dst = runtime.memory().getVU0Data();
                const size_t got = std::fread(dst, 1u, 4096u, fp);
                std::fclose(fp);
                std::fprintf(stderr, "[vu0seed] loaded %zu bytes from %s\n", got, seedPath);
            }
            else
            {
                std::fprintf(stderr, "[vu0seed] cannot open %s\n", seedPath);
            }
        }
        // The ADX detach handshake (see adxDetachProbe).
        installAdxDetachProbe(runtime);
        // Thread identity of the "stop all streams" chain (see streamStopProbe).
        installStreamStopProbes(runtime);
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x002E0880u);
            if (fn != nullptr)
            {
                gOrdSubmPrev = fn;
                runtime.replaceFunction(0x002E0880u, &orderSubmProbe);
            }
        }
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x001C8660u);
            if (fn != nullptr)
            {
                gOrdEnt0Prev = fn;
                runtime.replaceFunction(0x001C8660u, &orderEnt0Probe);
            }
        }
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x002E1F80u);
            if (fn != nullptr)
            {
                gOrdClm2Prev = fn;
                runtime.replaceFunction(0x002E1F80u, &orderClm2Probe);
            }
        }
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x00365700u);
            if (fn != nullptr)
            {
                gOrdPmPrev = fn;
                runtime.replaceFunction(0x00365700u, &orderPmProbe);
            }
        }
        // The yield gate (see orderGateProbe).
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x00126368u);
            if (fn != nullptr)
            {
                gOrdGatePrev = fn;
                runtime.replaceFunction(0x00126368u, &orderGateProbe);
            }
        }
        // The final link (see orderFc0Probe).
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x00233FC0u);
            if (fn != nullptr)
            {
                gOrdFc0Prev = fn;
                runtime.replaceFunction(0x00233FC0u, &orderFc0Probe);
            }
        }
        // The poll behind that link (see orderG248Probe).
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x00126248u);
            if (fn != nullptr)
            {
                gOrdG248Prev = fn;
                runtime.replaceFunction(0x00126248u, &orderG248Probe);
            }
        }
        // Does 0x233E50 return to its caller? (see orderE50Probe)
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x00233E50u);
            if (fn != nullptr)
            {
                gOrdE50Prev = fn;
                runtime.replaceFunction(0x00233E50u, &orderE50Probe);
            }
        }
        // Is the interior continuation 0x233EF4 ever dispatched? (see orderEf4Probe)
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x00233EF4u);
            std::fprintf(stderr, "[install] lookupFunction(0x233EF4) = %s\n", fn != nullptr ? "ok" : "NULL");
            if (fn != nullptr)
            {
                gOrdEf4Prev = fn;
                runtime.replaceFunction(0x00233EF4u, &orderEf4Probe);
            }
        }
        // ...and the same for 0x2DF5DC (see orderD5DCProbe)
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x002DF5DCu);
            std::fprintf(stderr, "[install] lookupFunction(0x2DF5DC) = %s\n", fn != nullptr ? "ok" : "NULL");
            if (fn != nullptr)
            {
                gOrdD5DCPrev = fn;
                runtime.replaceFunction(0x002DF5DCu, &orderD5DCProbe);
            }
        }
        // $ra before FUN_002DF590's final jr (see orderD0B0Probe)
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x002DF0B0u);
            if (fn != nullptr)
            {
                gOrdD0B0Prev = fn;
                runtime.replaceFunction(0x002DF0B0u, &orderD0B0Probe);
            }
        }

        // Release-chain heads (see orderRelAProbe).
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x002E0A70u);
            if (fn != nullptr)
            {
                gOrdRelAPrev = fn;
                runtime.replaceFunction(0x002E0A70u, &orderRelAProbe);
            }
        }
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x002E15C0u);
            if (fn != nullptr)
            {
                gOrdRelBPrev = fn;
                runtime.replaceFunction(0x002E15C0u, &orderRelBProbe);
            }
        }
        {
            PS2Runtime::RecompiledFunction fn = runtime.lookupFunction(0x002DF590u);
            if (fn != nullptr)
            {
                gOrdSub2Prev = fn;
                runtime.replaceFunction(0x002DF590u, &orderSub2Probe);
            }
        }

        // 0x1F8150 is the GS/VU1 worker loop:
        //     do { FUN_001f8000(); FUN_0015231c(); } while (true);
        // On hardware it runs as its own guest thread and the loop yields each iteration, so the game's own
        // microkernel owns it. Legacy host pump only (see legacyWorkerPumpsEnabled).
        if (legacyWorkerPumpsEnabled())
            runtime.replaceFunction(0x001F8150u,
                                [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                    // Guard against the flush path re-entering the worker
                                    // (FUN_0015231c -> FUN_00151ff0 -> FUN_00151e90 -> handler).
                                    static bool sInWorkerStep = false;
                                    static uint32_t sGuardHits = 0u;
                                    static uint32_t sEntries = 0u;
                                    if (sInWorkerStep)
                                    {
                                        ++sGuardHits;
                                        if (std::getenv("TOL_TRACE_GS") != nullptr && sGuardHits <= 20u)
                                        {
                                            std::fprintf(stderr,
                                                         "[gs] worker GUARD hit #%u ra=0x%08X entries=%u\n",
                                                         sGuardHits, GPR_U32(ctx, 31), sEntries);
                                        }
                                        ctx->pc = GPR_U32(ctx, 31);
                                        return;
                                    }
                                    sInWorkerStep = true;
                                    ++sEntries;
                                    const uint32_t savedRa = GPR_U32(ctx, 31);
                                    if (std::getenv("TOL_TRACE_GS") != nullptr)
                                    {
                                        static uint32_t sWorkerSteps = 0;
                                        ++sWorkerSteps;
                                        if (sWorkerSteps <= 8u || (sWorkerSteps % 5000u) == 0u)
                                        {
                                            std::fprintf(stderr, "[gs] worker step #%u ra=0x%08X\n",
                                                         sWorkerSteps, savedRa);
                                        }
                                    }

                                    PS2Runtime::RecompiledFunction step = runtime->lookupFunction(0x001F8000u);
                                    SET_GPR_U32(ctx, 31, 0x001F8160u);
                                    ctx->pc = 0x001F8000u;
                                    step(rdram, ctx, runtime);
                                    const uint32_t pcAfterStep = ctx->pc;

                                    PS2Runtime::RecompiledFunction flush = runtime->lookupFunction(0x0015231Cu);
                                    SET_GPR_U32(ctx, 31, 0x001F8168u);
                                    ctx->pc = 0x0015231Cu;
                                    flush(rdram, ctx, runtime);
                                    const uint32_t pcAfterSave = ctx->pc;

                                    sInWorkerStep = false;
                                    SET_GPR_U32(ctx, 31, savedRa);
                                    ctx->pc = savedRa;
                                    if (std::getenv("TOL_TRACE_GS") != nullptr && sEntries <= 20u)
                                    {
                                        std::fprintf(stderr,
                                                     "[gs] worker entry #%u savedRa=0x%08X afterStep=0x%08X "
                                                     "afterSave=0x%08X exit=0x%08X guardHits=%u\n",
                                                     sEntries, savedRa, pcAfterStep, pcAfterSave, savedRa,
                                                     sGuardHits);
                                    }
                                    if (std::getenv("TOL_TRACE_GS") != nullptr)
                                    {
                                        static uint32_t sFlagLogs = 0;
                                        if (sFlagLogs < 6u && rdram != nullptr)
                                        {
                                            uint32_t flagPtr = 0;
                                            std::memcpy(&flagPtr, rdram + 0x00407740u, sizeof(flagPtr));
                                            uint32_t flagVal = 0;
                                            if (flagPtr + sizeof(flagPtr) <= PS2_RAM_SIZE)
                                            {
                                                std::memcpy(&flagVal, rdram + flagPtr, sizeof(flagVal));
                                            }
                                            ++sFlagLogs;
                                            std::fprintf(stderr,
                                                         "[gs] flag ctx=0x00407740 ptr=0x%08X val=0x%08X sp=0x%08X\n",
                                                         flagPtr, flagVal, GPR_U32(ctx, 29));
                                        }
                                    }
                                });
        // The generated function resumes at interior labels (the loop back-edge
        // lands on 0x1F8168), and lookupFunction goes through the dense table
        // slot for that exact address, so replace every slot in the body too.
        if (legacyWorkerPumpsEnabled())
        {
            const PS2Runtime::RecompiledFunction workerStep = runtime.lookupFunction(0x001F8150u);
            for (uint32_t pc = 0x001F8154u; pc < 0x001F8170u; pc += 4u)
            {
                runtime.replaceFunction(pc, workerStep);
            }
        }

        if (legacyWorkerPumpsEnabled())
            installWorker2BackEdge(runtime);

        // Green-thread microkernel dump (TOL_TRACE_GTHREADS=1, see dumpGreenThreads).
        installGreenThreadProbe(runtime);


        // Script "finished?" entry point: this is the address the dispatchers actually call (the thunk at
        // 0x1F7340 jumps to FUN_001f88f0 by direct C++ call, so overriding 0x1F88F0 in the table would never
        // fire). Installed unconditionally because it carries the null-command-block fix.
        {
            PS2Runtime::RecompiledFunction scriptStatus = runtime.lookupFunction(kScriptStatusPc);
            if (scriptStatus != nullptr)
            {
                gScriptStatusPrev = scriptStatus;
                runtime.replaceFunction(kScriptStatusPc, &scriptStatusProbe);
            }
        }

        // Clear a stale transfer lock before the handler acquires it (see transferLockProbe).
        {
            PS2Runtime::RecompiledFunction lockFn = runtime.lookupFunction(kTransferLockPc);
            if (lockFn != nullptr)
            {
                gTransferLockPrev = lockFn;
                runtime.replaceFunction(kTransferLockPc, &transferLockProbe);
            }
        }

        // Pump the DVCI/ADXF engine whenever the guest yields (see yieldPump). Legacy host pump only: with the
        // guest microkernel running, 0x15231C's real save+yield must reach the run loop at 0x151F88.
        if (legacyWorkerPumpsEnabled())
        {
            PS2Runtime::RecompiledFunction yieldFn = runtime.lookupFunction(kYieldPc);
            PS2Runtime::RecompiledFunction dvciPump = runtime.lookupFunction(kDvciPumpPc);
            if (yieldFn != nullptr && dvciPump != nullptr)
            {
                gYieldPrev = yieldFn;
                gDvciPumpFn = dvciPump;
                runtime.replaceFunction(kYieldPc, &yieldPump);
            }
        }
        else if (std::getenv("TOL_YIELD_XFER") != nullptr)
        {
            // Guest microkernel: opt-in only (did not change the movie gate in testing).
            PS2Runtime::RecompiledFunction yieldFn = runtime.lookupFunction(kYieldPc);
            if (yieldFn != nullptr)
            {
                gYieldQueuePrev = yieldFn;
                runtime.replaceFunction(kYieldPc, &yieldQueueFix);
                std::fprintf(stderr, "[xfer] yield-queue installed on 0x0015231C\n");
            }
        }

        // Pump queued asset transfers from the I/O wait (see ioPumpProbe). Legacy host pump only: the microkernel
        // dispatches worker 2 itself, and re-entering it from the main stack kills thread 1.
        if (legacyWorkerPumpsEnabled())
        {
            PS2Runtime::RecompiledFunction ioPump = runtime.lookupFunction(kIoPumpPc);
            if (ioPump != nullptr)
            {
                gIoPumpPrev = ioPump;
                runtime.replaceFunction(kIoPumpPc, &ioPumpProbe);
            }
        }
        else
        {
            // Always wrap the I/O wait so the opt-in prio-4 pump is available; with TOL_PUMP_PRIO4 unset the
            // wrapper runs the original wait and nothing else.
            PS2Runtime::RecompiledFunction ioWait = runtime.lookupFunction(kIoPumpPc);
            if (ioWait != nullptr)
            {
                gIoWaitPrio4Prev = ioWait;
                runtime.replaceFunction(kIoPumpPc, &ioWaitPrio4Probe);
            }
        }

        // Async load job probes (see loadStartProbe/loadStatusProbe).
        if (loadTraceEnabled())
        {
            PS2Runtime::RecompiledFunction loadStart = runtime.lookupFunction(kLoadStartPc);
            if (loadStart != nullptr)
            {
                gLoadStartPrev = loadStart;
                runtime.replaceFunction(kLoadStartPc, &loadStartProbe);
            }
            PS2Runtime::RecompiledFunction loadStatus = runtime.lookupFunction(kLoadStatusPc);
            if (loadStatus != nullptr)
            {
                gLoadStatusPrev = loadStatus;
                runtime.replaceFunction(kLoadStatusPc, &loadStatusProbe);
            }
            PS2Runtime::RecompiledFunction resourceLookup = runtime.lookupFunction(kResourceLookupPc);
            if (resourceLookup != nullptr)
            {
                gResourceLookupPrev = resourceLookup;
                runtime.replaceFunction(kResourceLookupPc, &resourceLookupProbe);
            }
            PS2Runtime::RecompiledFunction transferSubmit = runtime.lookupFunction(kTransferSubmitPc);
            if (transferSubmit != nullptr)
            {
                gTransferSubmitPrev = transferSubmit;
                runtime.replaceFunction(kTransferSubmitPc, &transferSubmitProbe);
            }
            PS2Runtime::RecompiledFunction reapFn = runtime.lookupFunction(kReapPc);
            if (reapFn != nullptr)
            {
                gReapPrev = reapFn;
                runtime.replaceFunction(kReapPc, &reapProbe);
            }
            PS2Runtime::RecompiledFunction handlerFn = runtime.lookupFunction(0x001F8530u);
            if (handlerFn != nullptr)
            {
                gTransferHandlerPrev = handlerFn;
                runtime.replaceFunction(0x001F8530u, &transferHandlerEntryProbe);
            }
            std::fprintf(stderr, "[load] probes installed on 0x%08X/0x%08X/0x%08X\n", kLoadStartPc, kLoadStatusPc,
                         kResourceLookupPc);
        }

        // Wait for pending transfers while driving the guest scheduler (see drivePendingTransfer).
        // EXPERIMENTAL / OFF BY DEFAULT: see the note at the status-stub block above.
        if (std::getenv("TOL_VIF_STATUS_WAIT") != nullptr && std::getenv("TOL_VIF_STATUS_REAL") != nullptr)
        {
            PS2Runtime::RecompiledFunction schedEntry = runtime.lookupFunction(kSchedEntryPc);
            PS2Runtime::RecompiledFunction statusThunk = runtime.lookupFunction(kStatusThunkPc);
            PS2Runtime::RecompiledFunction statusReal = runtime.lookupFunction(kStatusRealPc);
            if (schedEntry != nullptr && statusThunk != nullptr)
            {
                gSchedEntryFn = schedEntry;
                gStatusThunkPrev = statusThunk;
                runtime.replaceFunction(kStatusThunkPc, &statusThunkWait);
                if (statusReal != nullptr)
                {
                    gStatusRealPrev = statusReal;
                    runtime.replaceFunction(kStatusRealPc, &statusRealWait);
                }
                std::fprintf(stderr, "[load] transfer status wait installed (pumps guest scheduler)\n");
            }
        }

        // Script-context probes (see scriptPeekProbe/scriptAdvanceProbe).
        if (scriptTraceEnabled())
        {
            PS2Runtime::RecompiledFunction scriptPeek = runtime.lookupFunction(kScriptPeekPc);
            if (scriptPeek != nullptr)
            {
                gScriptPeekPrev = scriptPeek;
                runtime.replaceFunction(kScriptPeekPc, &scriptPeekProbe);
            }
            PS2Runtime::RecompiledFunction scriptAdvance = runtime.lookupFunction(kScriptAdvancePc);
            if (scriptAdvance != nullptr)
            {
                gScriptAdvancePrev = scriptAdvance;
                runtime.replaceFunction(kScriptAdvancePc, &scriptAdvanceProbe);
            }
            std::fprintf(stderr, "[script] probes installed on 0x%08X/0x%08X/0x%08X\n", kScriptStatusPc,
                         kScriptPeekPc, kScriptAdvancePc);
        }
        // 0x1F8480 is the VIF1 transfer status read used by the loading
        // callback 0x1660A0: it returns record[2] from the guest transfer table
        // at 0x4A72C0, which the runtime never retires (the VIF1 DMA packet is
        // not executed to completion), so it stays 2 (busy) forever and
        // FUN_00166010 never leaves its wait loop. The host GS backend already
        // consumes submitted packets synchronously, so report the transfer as
        // complete. The callback dispatches to thunk 0x1F7310, whose generated
        // body calls FUN_001f8480_0x1f8480 directly (bypassing the table), so
        // both slots are replaced.
        {
            // Forced "transfer complete" (opt-in, TOL_VIF_STATUS_STUB=1).
            //
            // FUN_001660A0 waits as  while (FUN_001f8480(handle) != 0) { FUN_0015231C(); }
            // and the yield really does return to the guest run loop (FUN_00151E90 at 0x151F88), so the
            // microkernel keeps running other threads while this one waits - verified on hardware
            // 2026-11-06. The earlier claim that "the wait only yields and nothing pumps I/O" was wrong.
            // Leaving the stub off is the truthful configuration; the deadlock it used to hide is the
            // thing to diagnose (see TOL_TRACE_XFER).
            // DEFAULT OFF as of the 2026-11-06 reassessment: 0x1F8480 reads desc[2] from the *guest's own*
            // transfer table (0x4A72C0 + (handle & 0x3F) * 0x2C, validated against desc[0x8]) - it is not a
            // hardware register, so answering it with a constant fabricates guest state and makes the waiter
            // proceed before the data lands. Opt in with TOL_VIF_STATUS_STUB=1 to reproduce the old race.
            if (std::getenv("TOL_VIF_STATUS_STUB") != nullptr)
            {
                PS2Runtime::RecompiledFunction statusDone =
                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *) {
                        (void)rdram;
                        SET_GPR_S32(ctx, 2, 0);
                        ctx->pc = GPR_U32(ctx, 31);
                    };
                runtime.replaceFunction(0x001F7310u, statusDone);
                runtime.replaceFunction(0x001F8480u, statusDone);
            }
        }
        if (tickTraceEnabled())
        {
            PS2Runtime::RecompiledFunction original = runtime.lookupFunction(kTickLoopPc);
            if (original == nullptr)
            {
                std::fprintf(stderr, "[tick] 0x%08X is not in the function table\n", kTickLoopPc);
            }
            else
            {
                gTickOriginal = original;
                runtime.replaceFunction(kTickLoopPc, &tickProbe);
                std::fprintf(stderr, "[tick] probe installed on 0x%08X (state 0x%08X)\n", kTickLoopPc, kTickState);
            }
        }
        if (dvciTraceEnabled())
        {
            PS2Runtime::RecompiledFunction original = runtime.lookupFunction(kDvciPollPc);
            if (original == nullptr)
            {
                std::fprintf(stderr, "[dvci] 0x%08X is not in the function table\n", kDvciPollPc);
            }
            else
            {
                gDvciPollOriginal = original;
                runtime.replaceFunction(kDvciPollPc, &dvciPollProbe);
                std::fprintf(stderr, "[dvci] probe installed on 0x%08X\n", kDvciPollPc);
            }
            PS2Runtime::RecompiledFunction errorPrint = runtime.lookupFunction(kDvciErrorPrintPc);
            if (errorPrint != nullptr)
            {
                gDvciErrorPrintOriginal = errorPrint;
                runtime.replaceFunction(kDvciErrorPrintPc, &dvciErrorPrintProbe);
                std::fprintf(stderr, "[dvci] error-print probe installed on 0x%08X\n", kDvciErrorPrintPc);
            }
            PS2Runtime::RecompiledFunction start = runtime.lookupFunction(kDvciStartPc);
            if (start != nullptr)
            {
                gDvciStartOriginal = start;
                runtime.replaceFunction(kDvciStartPc, &dvciStartProbe);
                std::fprintf(stderr, "[dvci] start probe installed on 0x%08X\n", kDvciStartPc);
            }
            PS2Runtime::RecompiledFunction step = runtime.lookupFunction(kAdxfStepPc);
            if (step != nullptr)
            {
                gAdxfStepOriginal = step;
                runtime.replaceFunction(kAdxfStepPc, &adxfStepProbe);
                std::fprintf(stderr, "[adxf] step probe installed on 0x%08X\n", kAdxfStepPc);
            }
            PS2Runtime::RecompiledFunction tick = runtime.lookupFunction(kDvciTickPc);
            if (tick != nullptr)
            {
                gDvciTickOriginal = tick;
                runtime.replaceFunction(kDvciTickPc, &dvciTickProbe);
                std::fprintf(stderr, "[dvci] tick probe installed on 0x%08X\n", kDvciTickPc);
            }
            PS2Runtime::RecompiledFunction read = runtime.lookupFunction(kCriDeviceReadPc);
            if (read != nullptr)
            {
                gCriReadOriginal = read;
                runtime.replaceFunction(kCriDeviceReadPc, &criReadProbe);
                std::fprintf(stderr, "[dvci] device read probe installed on 0x%08X\n", kCriDeviceReadPc);
            }
            PS2Runtime::RecompiledFunction gameRead = runtime.lookupFunction(kGameReadPc);
            if (gameRead != nullptr)
            {
                gGameReadOriginal = gameRead;
                runtime.replaceFunction(kGameReadPc, &gameReadProbe);
                std::fprintf(stderr, "[dvci] game read probe installed on 0x%08X\n", kGameReadPc);
            }
            PS2Runtime::RecompiledFunction adxfRead = runtime.lookupFunction(kAdxfReadStepPc);
            if (adxfRead != nullptr)
            {
                gAdxfReadStepOriginal = adxfRead;
                runtime.replaceFunction(kAdxfReadStepPc, &adxfReadStepProbe);
                std::fprintf(stderr, "[adxf] read step probe installed on 0x%08X\n", kAdxfReadStepPc);
            }
            PS2Runtime::RecompiledFunction adxfArm = runtime.lookupFunction(kAdxfArmPc);
            if (adxfArm != nullptr)
            {
                gAdxfArmOriginal = adxfArm;
                runtime.replaceFunction(kAdxfArmPc, &adxfArmProbe);
                std::fprintf(stderr, "[adxf] arm probe installed on 0x%08X\n", kAdxfArmPc);
            }
            PS2Runtime::RecompiledFunction adxfPump = runtime.lookupFunction(kAdxfPumpPc);
            if (adxfPump != nullptr)
            {
                gAdxfPumpOriginal = adxfPump;
                runtime.replaceFunction(kAdxfPumpPc, &adxfPumpProbe);
                std::fprintf(stderr, "[adxf] pump probe installed on 0x%08X\n", kAdxfPumpPc);
            }
            PS2Runtime::RecompiledFunction ioWait = runtime.lookupFunction(kIoWaitPc);
            if (ioWait != nullptr)
            {
                gIoWaitOriginal = ioWait;
                runtime.replaceFunction(kIoWaitPc, &ioWaitProbe);
                std::fprintf(stderr, "[adxf] io-wait probe installed on 0x%08X\n", kIoWaitPc);
            }
        }

        // Unconditional DVCI completion fix (see dvciCompletionFix). Installed after the trace probe, so it wraps
        // the probe when TOL_TRACE_DVCI is on and the plain poll otherwise.
        gDvciCompletionPrev = runtime.lookupFunction(kDvciPollPc);
        runtime.replaceFunction(kDvciPollPc, &dvciCompletionFix);

        // Behaviour-changing replacements live OUTSIDE the TOL_TRACE_DVCI gate; each is enabled by its own variable.
        // Gating them behind the trace made the window fix look timing-dependent - it was simply never installed
        // unless the probes were on. The DVCI size shim that used to live here is gone: the file server's open
        // reply carries the byte size now, so the guest derives the sector count itself.
        if (std::getenv("TOL_CRI_IO_LATENCY") != nullptr)
        {
            PS2Runtime::RecompiledFunction status = runtime.lookupFunction(kCriDeviceStatusPc);
            if (status != nullptr)
            {
                gCriStatusOriginal = status;
                runtime.replaceFunction(kCriDeviceStatusPc, &criStatusLatencyProbe);
                std::fprintf(stderr, "[dvci] io-latency shim installed on 0x%08X\n", kCriDeviceStatusPc);
            }
        }
        // CRI pump placement: slot 5 gets the full main-thread pump (FUN_00198230) instead of the SJRBF-only
        // FUN_00198210. Unconditional - this is a fix, not a probe (see the block comment at the definition).
        {
            PS2Runtime::RecompiledFunction registrar = runtime.lookupFunction(kPumpRegisterPc);
            if (registrar != nullptr)
            {
                gPumpRegisterOriginal = registrar;
                runtime.replaceFunction(kPumpRegisterPc, &pumpRegisterProbe);
            }
            else
            {
                std::fprintf(stderr, "[cri] 0x%08X (pump registrar) is not in the function table\n",
                             kPumpRegisterPc);
            }
        }
        if (std::getenv("TOL_TRACE_CRI_TIME") != nullptr)
        {
            PS2Runtime::RecompiledFunction original = runtime.lookupFunction(kCriStateMachinePc);
            if (original != nullptr)
            {
                gCriStateOriginal = original;
                runtime.replaceFunction(kCriStateMachinePc, &criStateTimeProbe);
                std::fprintf(stderr, "[cri] time probe installed on 0x%08X\n", kCriStateMachinePc);
            }
            else
            {
                std::fprintf(stderr, "[cri] 0x%08X (state machine) is not in the function table\n",
                             kCriStateMachinePc);
            }
        }
        std::fprintf(stderr, "[tol] no native overrides installed (the Timer-2 override was withdrawn)\n");
    }
}



// ---------------------------------------------------------------------------------------------------
// entry_003a3198: NOT CODE - a data region the Ghidra export decoded as a function.
//
// The export gives this "function" 47,418 table slots covering 0x003A3198..0x003D167C (step 4), the
// range that holds the game's texture/CLUT blobs, vtables and lookup tables (e.g. the texture at
// 0x3A7000 and the sprite vtable at 0x3D4CA0). It is the single TU that makes the dense corpus
// unbuildable: 11.5 MB of source with one `case` per byte address, ~52 min at -O0 and 112 min at -O2,
// and every byte of it is data being decoded as instructions.
//
// The dense corpus (data/output_dense, 544 cases for entry_0015c7e0 - the row that contains the sprite
// VU0 transform at 0x15CCB0) is the corpus that fixes the interior-entry defect, so this one TU is
// replaced here by a stub instead of being compiled. Its source file is kept as
// data/output_dense/entry_003a3198_0x3a3198.cpp.disabled.
//
// Behaviour: none of these addresses is ever executed, but if a stray indirect branch ever lands in the
// range, returning to $ra (exactly what a `jr $ra` at the first byte would do) is strictly safer than
// executing texture bytes as MIPS.
extern "C" int TOL_STUB_003A3198_KEEP_LINKAGE;
int TOL_STUB_003A3198_KEEP_LINKAGE = 0;

void entry_003a3198_0x3a3198(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    (void)rdram;
    (void)runtime;
    ctx->pc = GPR_U32(ctx, 31);
}
