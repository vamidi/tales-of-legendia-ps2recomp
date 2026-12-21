// DVCI / ADXF / CRI I/O probes and fixes.
// See cri_dvci_io.h for the guest functions, memory layout and environment switches.

#include "cri_dvci_io.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/features/common/feature_state.h"
#include "runtime/features/io/sif_rpc_file_server.h"
#include "runtime/tol_env.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

// Windows timing APIs used by the CRI/ADXF timing probes (GetThreadTimes).
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace tol::features::criDvciIo
{
    namespace
    {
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

    struct CriStatusDefer
    {
        uint32_t handle = 0u;
        bool deferred = false;
    };

    // Mutable probe/original-function state for the DVCI/ADXF/CRI diagnostics and fixes. Kept in
    // one struct instead of loose translation-unit globals.
    struct CriDvciIoState
    {
        PS2Runtime::RecompiledFunction dvciPollOriginal = nullptr;
        PS2Runtime::RecompiledFunction dvciErrorPrintOriginal = nullptr;
        PS2Runtime::RecompiledFunction dvciStartOriginal = nullptr;
        PS2Runtime::RecompiledFunction adxfStepOriginal = nullptr;
        uint32_t adxfStepCalls = 0u;
        uint64_t adxfStepWallNs = 0u;
        uint64_t adxfStepCpuNs = 0u;
        PS2Runtime::RecompiledFunction criStateOriginal = nullptr;
        uint64_t criStateCalls = 0u;
        uint64_t criStateWallNs = 0u;
        uint64_t criStateCpuNs = 0u;
        PS2Runtime::RecompiledFunction dvciTickOriginal = nullptr;
        PS2Runtime::RecompiledFunction criStatusOriginal = nullptr;
        CriStatusDefer criStatusDefer[8] = {};
        PS2Runtime::RecompiledFunction criReadOriginal = nullptr;
        PS2Runtime::RecompiledFunction adxfReadStepOriginal = nullptr;
        PS2Runtime::RecompiledFunction adxfArmOriginal = nullptr;
        PS2Runtime::RecompiledFunction adxfPumpOriginal = nullptr;
        PS2Runtime::RecompiledFunction ioWaitOriginal = nullptr;
        uint32_t pumpCalls = 0u;
        uint32_t pumpBlocked = 0u;
        PS2Runtime::RecompiledFunction gameReadOriginal = nullptr;
        PS2Runtime::RecompiledFunction pumpRegisterOriginal = nullptr;
        PS2Runtime::RecompiledFunction dvciCompletionPrev = nullptr;
    };
    CriDvciIoState gIoState;

    bool dvciTraceEnabled()
    {
        static const bool enabled = tol::env::present("TOL_TRACE_DVCI");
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
        if (gIoState.dvciErrorPrintOriginal != nullptr)
            gIoState.dvciErrorPrintOriginal(rdram, ctx, runtime);
    }

    constexpr uint32_t kDvciStartPc = 0x00196058u;

    void dvciStartProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t sStarts = 0u;
        const uint32_t call = ++sStarts;
        const uint32_t index = GPR_U32(ctx, 4);

        if (gIoState.dvciStartOriginal != nullptr)
            gIoState.dvciStartOriginal(rdram, ctx, runtime);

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
    // Shared counter: the poll freeze is really the question "is anyone still pumping the ADXF streams?", so
    // the poll line reports how many times the stream step has run so far.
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
        ++gIoState.adxfStepCalls;

        if (log)
            dumpStream(rdram, ctx, runtime, stream, "step-in ");

        if (gIoState.adxfStepOriginal != nullptr)
        {
            const auto wall0 = std::chrono::steady_clock::now();
            const uint64_t cpu0 = threadCpuTimeNs();
            gIoState.adxfStepOriginal(rdram, ctx, runtime);
            const uint64_t cpu1 = threadCpuTimeNs();
            const auto wall1 = std::chrono::steady_clock::now();
            gIoState.adxfStepWallNs += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(wall1 - wall0).count());
            gIoState.adxfStepCpuNs += cpu1 - cpu0;
            if ((gIoState.adxfStepCalls % 100u) == 0u)
            {
                const double wallMs = static_cast<double>(gIoState.adxfStepWallNs) / 1.0e6;
                const double cpuMs = static_cast<double>(gIoState.adxfStepCpuNs) / 1.0e6;
                const double ratio = gIoState.adxfStepWallNs != 0u
                                         ? static_cast<double>(gIoState.adxfStepCpuNs) / static_cast<double>(gIoState.adxfStepWallNs)
                                         : 0.0;
                const double stepsPerRead =
                    tol::features::sifRpcFileServer::gameFileReadCount() != 0u
                        ? static_cast<double>(gIoState.adxfStepCalls) / static_cast<double>(tol::features::sifRpcFileServer::gameFileReadCount())
                        : 0.0;
                std::fprintf(stderr,
                             "[adxf-time] steps=%u wall=%.1fms cpu=%.1fms cpu/wall=%.3f reads=%u steps/read=%.2f\n",
                             gIoState.adxfStepCalls, wallMs, cpuMs, ratio, tol::features::sifRpcFileServer::gameFileReadCount(), stepsPerRead);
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

    void criStateTimeProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const auto wall0 = std::chrono::steady_clock::now();
        const uint64_t cpu0 = threadCpuTimeNs();
        if (gIoState.criStateOriginal != nullptr)
            gIoState.criStateOriginal(rdram, ctx, runtime);
        const uint64_t cpu1 = threadCpuTimeNs();
        const auto wall1 = std::chrono::steady_clock::now();
        gIoState.criStateWallNs += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(wall1 - wall0).count());
        gIoState.criStateCpuNs += cpu1 - cpu0;
        ++gIoState.criStateCalls;
        if ((gIoState.criStateCalls % 100u) == 0u)
        {
            const double wallMs = static_cast<double>(gIoState.criStateWallNs) / 1.0e6;
            const double cpuMs = static_cast<double>(gIoState.criStateCpuNs) / 1.0e6;
            const double ratio =
                gIoState.criStateWallNs != 0u ? static_cast<double>(gIoState.criStateCpuNs) / static_cast<double>(gIoState.criStateWallNs)
                                      : 0.0;
            const double stepsPerRead = tol::features::sifRpcFileServer::gameFileReadCount() != 0u
                                            ? static_cast<double>(gIoState.adxfStepCalls) /
                                                  static_cast<double>(tol::features::sifRpcFileServer::gameFileReadCount())
                                            : 0.0;
            std::fprintf(stderr,
                         "[cri-time] calls=%llu wall=%.1fms cpu=%.1fms cpu/wall=%.3f | steps=%u reads=%u "
                         "steps/read=%.2f\n",
                         static_cast<unsigned long long>(gIoState.criStateCalls), wallMs, cpuMs, ratio, gIoState.adxfStepCalls,
                         tol::features::sifRpcFileServer::gameFileReadCount(), stepsPerRead);
        }
    }

    // FUN_001973A8 is the DVCI progress tick: it walks 16 handles at 0x00390738 (stride 0x44) and calls the credit
    // routine FUN_001972E0 for every handle whose byte 0 is 1. The pump runs it ~35x per run but the credit routine
    // is entered once, so the active flag the iterator sees is not the one the poll reports - this probe prints the
    // flags from inside the pump to settle it.
    constexpr uint32_t kDvciTickPc = 0x001973A8u;
    constexpr uint32_t kDvciHandleTable = 0x00390738u;
    constexpr uint32_t kDvciHandleStride = 0x44u;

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
        if (gIoState.dvciTickOriginal != nullptr)
            gIoState.dvciTickOriginal(rdram, ctx, runtime);
    }

    // ---------------------------------------------------------------------------------------------------------
    // CRI I/O LATENCY (TOL_CRI_IO_LATENCY=1) - diagnostic.
    //
    // FUN_00197940 pumps as `FUN_0019f468(); FUN_0019f468(); FUN_001973a8();` and the tick FUN_001973a8 (which
    // credits the DVCI handle) therefore samples the ADXF stream AFTER two stream pumps. Our file RPCs complete
    // synchronously, so a read goes 2 (reading) -> 3 (done) -> 2 (next read armed) inside one cycle and the tick
    // almost never observes 3: measured 1 observation in 148k polls, which is why the 430-entry AFS table freezes at
    // 255 entries. Real hardware takes milliseconds, so state 3 survives many pump cycles.
    //
    // This wrapper gives every completed device read one extra poll of latency (reports "busy" once, then "done"),
    // restoring the window the guest's state machine expects.
    constexpr uint32_t kCriDeviceStatusPc = 0x001ADAF8u;


    void criStatusLatencyProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t handle = GPR_U32(ctx, 4);

        if (gIoState.criStatusOriginal != nullptr)
            gIoState.criStatusOriginal(rdram, ctx, runtime);

        const uint32_t status = GPR_U32(ctx, 2);
        if (status != 1u || handle == 0u)
            return;

        CriStatusDefer *slot = nullptr;
        for (CriStatusDefer &entry : gIoState.criStatusDefer)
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

    void criReadProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t handle = GPR_U32(ctx, 4);
        const uint32_t blocks = GPR_U32(ctx, 5);
        const uint32_t buffer = GPR_U32(ctx, 6);
        const bool valid = handle >= 0x00100000u && handle < 0x02000000u;
        const uint8_t before = valid ? runtime->Load8(rdram, ctx, handle + 2u) : 0u;

        if (gIoState.criReadOriginal != nullptr)
            gIoState.criReadOriginal(rdram, ctx, runtime);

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
        if (gIoState.adxfReadStepOriginal != nullptr)
            gIoState.adxfReadStepOriginal(rdram, ctx, runtime);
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
        if (gIoState.adxfArmOriginal != nullptr)
            gIoState.adxfArmOriginal(rdram, ctx, runtime);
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

    void adxfPumpProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t guard = runtime->Load32(rdram, ctx, 0x00393208u);
        ++gIoState.pumpCalls;
        if (guard != 0u)
            ++gIoState.pumpBlocked;
        if (gIoState.pumpCalls <= 10u || (gIoState.pumpCalls % 500u) == 0u)
        {
            std::fprintf(stderr, "[adxf-pump] #%u guard=%u blocked=%u\n", gIoState.pumpCalls, guard, gIoState.pumpBlocked);
        }
        if (gIoState.adxfPumpOriginal != nullptr)
            gIoState.adxfPumpOriginal(rdram, ctx, runtime);

        // A completed pump walks the guard 1..6 and clears it. Anything else means the pump left the
        // state machine mid-sequence - either a checkpoint bail (the recompiled body returns and the
        // scheduler resumes at ctx->pc later) or a dropped invocation - and every later call then
        // early-returns at `if (DAT_00393208 != 0)`. Log the transitions, not every call.
        const uint32_t after = runtime->Load32(rdram, ctx, 0x00393208u);
        if (gIoState.pumpCalls == 60u || gIoState.pumpCalls == 2000u)
        {
            if (const char *dumpPath = tol::env::cstr("TOL_DUMP_VRAM"))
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
                             gIoState.pumpCalls, guard, after, ctx->pc, GPR_U32(ctx, 31), GPR_U32(ctx, 29));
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
        if (gIoState.ioWaitOriginal != nullptr)
            gIoState.ioWaitOriginal(rdram, ctx, runtime);
    }

    // ---------------------------------------------------------------------------------------------------------
    // GAME READ CLIENT PROBE (TOL_TRACE_DVCI=1) - diagnostic.
    //
    // FUN_001029a8 is the game's block-read client (sid 0x80000595 fn 1). The SJRBF request machine
    // FUN_001ab4f8 turns state 1 into state 9 (device error) exactly when this returns anything but 1, and the
    // DVCI completion poll FUN_001ad220 then latches the entry to 3, which is the ADXF "discard" branch.
    constexpr uint32_t kGameReadPc = 0x001029A8u;

    void gameReadProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t handle = GPR_U32(ctx, 4);
        const uint32_t blocks = GPR_U32(ctx, 5);
        const uint32_t buffer = GPR_U32(ctx, 6);
        const uint32_t desc = GPR_U32(ctx, 7);
        const uint32_t ra = GPR_U32(ctx, 31);

        if (gIoState.gameReadOriginal != nullptr)
            gIoState.gameReadOriginal(rdram, ctx, runtime);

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
        if (gIoState.pumpRegisterOriginal != nullptr)
            gIoState.pumpRegisterOriginal(rdram, ctx, runtime);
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
                         call, tol::state::frameTicks, indexAtEntry, static_cast<int32_t>(ptidAtEntry), stateAtEntry, countAtEntry,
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
                         streamActive, gIoState.adxfStepCalls, abxrGate, slot5Pump, slot4Pump);
        }

        const bool log = call <= 16u || (call % 512u) == 0u || indexAtEntry == 5u;
        if (gIoState.dvciPollOriginal != nullptr)
            gIoState.dvciPollOriginal(rdram, ctx, runtime);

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

    void dvciCompletionFix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t index = GPR_U32(ctx, 4);
        if (gIoState.dvciCompletionPrev != nullptr)
            gIoState.dvciCompletionPrev(rdram, ctx, runtime);

        const int32_t result = static_cast<int32_t>(GPR_U32(ctx, 2));
        const uint32_t active = runtime->Load32(rdram, ctx, kDvciLoadIndex);
        const uint32_t handle =
            (index < 16u) ? runtime->Load32(rdram, ctx, kDvciRequestTable + index * 4u) : 0u;
        uint32_t count = 0u;
        if (handle >= 0x00100000u && handle < 0x02000000u)
            count = runtime->Load32(rdram, ctx, handle + 8u);
        const uint32_t progress = runtime->Load32(rdram, ctx, kDvciProgress);
        if (tol::env::present("TOL_TRACE_DVCI"))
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

        if (tol::env::present("TOL_TRACE_DVCI"))
            std::fprintf(stderr, "[dvci-done] idx=%u count=%u progress=%u\n", index, count, progress);

        runtime->Store32(rdram, ctx, kDvciHandlePtr, 0u);
        runtime->Store32(rdram, ctx, kDvciLoadIndex, 0xFFFFFFFFu);
        runtime->Store32(rdram, ctx, kDvciProgress, 0u);
        runtime->Store32(rdram, ctx, kDvciBlocks, 0u);
        SET_GPR_S32(ctx, 2, 3);
    }

        class CriDvciIoFeature
        {
        public:
            static CriDvciIoFeature &instance()
            {
                static CriDvciIoFeature feature;
                return feature;
            }

            void install(PS2Runtime &runtime);
        };
    } // namespace

    void CriDvciIoFeature::install(PS2Runtime &runtime)
    {
        if (dvciTraceEnabled())
        {
            PS2Runtime::RecompiledFunction original = runtime.lookupFunction(kDvciPollPc);
            if (original == nullptr)
            {
                std::fprintf(stderr, "[dvci] 0x%08X is not in the function table\n", kDvciPollPc);
            }
            else
            {
                gIoState.dvciPollOriginal = original;
                runtime.replaceFunction(kDvciPollPc, &dvciPollProbe);
                std::fprintf(stderr, "[dvci] probe installed on 0x%08X\n", kDvciPollPc);
            }
            PS2Runtime::RecompiledFunction errorPrint = runtime.lookupFunction(kDvciErrorPrintPc);
            if (errorPrint != nullptr)
            {
                gIoState.dvciErrorPrintOriginal = errorPrint;
                runtime.replaceFunction(kDvciErrorPrintPc, &dvciErrorPrintProbe);
                std::fprintf(stderr, "[dvci] error-print probe installed on 0x%08X\n", kDvciErrorPrintPc);
            }
            PS2Runtime::RecompiledFunction start = runtime.lookupFunction(kDvciStartPc);
            if (start != nullptr)
            {
                gIoState.dvciStartOriginal = start;
                runtime.replaceFunction(kDvciStartPc, &dvciStartProbe);
                std::fprintf(stderr, "[dvci] start probe installed on 0x%08X\n", kDvciStartPc);
            }
            PS2Runtime::RecompiledFunction step = runtime.lookupFunction(kAdxfStepPc);
            if (step != nullptr)
            {
                gIoState.adxfStepOriginal = step;
                runtime.replaceFunction(kAdxfStepPc, &adxfStepProbe);
                std::fprintf(stderr, "[adxf] step probe installed on 0x%08X\n", kAdxfStepPc);
            }
            PS2Runtime::RecompiledFunction tick = runtime.lookupFunction(kDvciTickPc);
            if (tick != nullptr)
            {
                gIoState.dvciTickOriginal = tick;
                runtime.replaceFunction(kDvciTickPc, &dvciTickProbe);
                std::fprintf(stderr, "[dvci] tick probe installed on 0x%08X\n", kDvciTickPc);
            }
            PS2Runtime::RecompiledFunction read = runtime.lookupFunction(kCriDeviceReadPc);
            if (read != nullptr)
            {
                gIoState.criReadOriginal = read;
                runtime.replaceFunction(kCriDeviceReadPc, &criReadProbe);
                std::fprintf(stderr, "[dvci] device read probe installed on 0x%08X\n", kCriDeviceReadPc);
            }
            PS2Runtime::RecompiledFunction gameRead = runtime.lookupFunction(kGameReadPc);
            if (gameRead != nullptr)
            {
                gIoState.gameReadOriginal = gameRead;
                runtime.replaceFunction(kGameReadPc, &gameReadProbe);
                std::fprintf(stderr, "[dvci] game read probe installed on 0x%08X\n", kGameReadPc);
            }
            PS2Runtime::RecompiledFunction adxfRead = runtime.lookupFunction(kAdxfReadStepPc);
            if (adxfRead != nullptr)
            {
                gIoState.adxfReadStepOriginal = adxfRead;
                runtime.replaceFunction(kAdxfReadStepPc, &adxfReadStepProbe);
                std::fprintf(stderr, "[adxf] read step probe installed on 0x%08X\n", kAdxfReadStepPc);
            }
            PS2Runtime::RecompiledFunction adxfArm = runtime.lookupFunction(kAdxfArmPc);
            if (adxfArm != nullptr)
            {
                gIoState.adxfArmOriginal = adxfArm;
                runtime.replaceFunction(kAdxfArmPc, &adxfArmProbe);
                std::fprintf(stderr, "[adxf] arm probe installed on 0x%08X\n", kAdxfArmPc);
            }
            PS2Runtime::RecompiledFunction adxfPump = runtime.lookupFunction(kAdxfPumpPc);
            if (adxfPump != nullptr)
            {
                gIoState.adxfPumpOriginal = adxfPump;
                runtime.replaceFunction(kAdxfPumpPc, &adxfPumpProbe);
                std::fprintf(stderr, "[adxf] pump probe installed on 0x%08X\n", kAdxfPumpPc);
            }
            PS2Runtime::RecompiledFunction ioWait = runtime.lookupFunction(kIoWaitPc);
            if (ioWait != nullptr)
            {
                gIoState.ioWaitOriginal = ioWait;
                runtime.replaceFunction(kIoWaitPc, &ioWaitProbe);
                std::fprintf(stderr, "[adxf] io-wait probe installed on 0x%08X\n", kIoWaitPc);
            }
        }

        // Unconditional DVCI completion fix (see dvciCompletionFix). Installed after the trace probe, so it wraps
        // the probe when TOL_TRACE_DVCI is on and the plain poll otherwise.
        gIoState.dvciCompletionPrev = runtime.lookupFunction(kDvciPollPc);
        runtime.replaceFunction(kDvciPollPc, &dvciCompletionFix);

        // Behaviour-changing replacements live OUTSIDE the TOL_TRACE_DVCI gate; each is enabled by its own variable.
        // Gating them behind the trace made the window fix look timing-dependent - it was simply never installed
        // unless the probes were on. The DVCI size shim that used to live here is gone: the file server's open
        // reply carries the byte size now, so the guest derives the sector count itself.
        if (tol::env::present("TOL_CRI_IO_LATENCY"))
        {
            PS2Runtime::RecompiledFunction status = runtime.lookupFunction(kCriDeviceStatusPc);
            if (status != nullptr)
            {
                gIoState.criStatusOriginal = status;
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
                gIoState.pumpRegisterOriginal = registrar;
                runtime.replaceFunction(kPumpRegisterPc, &pumpRegisterProbe);
            }
            else
            {
                std::fprintf(stderr, "[cri] 0x%08X (pump registrar) is not in the function table\n",
                             kPumpRegisterPc);
            }
        }
        if (tol::env::present("TOL_TRACE_CRI_TIME"))
        {
            PS2Runtime::RecompiledFunction original = runtime.lookupFunction(kCriStateMachinePc);
            if (original != nullptr)
            {
                gIoState.criStateOriginal = original;
                runtime.replaceFunction(kCriStateMachinePc, &criStateTimeProbe);
                std::fprintf(stderr, "[cri] time probe installed on 0x%08X\n", kCriStateMachinePc);
            }
            else
            {
                std::fprintf(stderr, "[cri] 0x%08X (state machine) is not in the function table\n",
                             kCriStateMachinePc);
            }
        }
    }

    void install(PS2Runtime &runtime)
    {
        CriDvciIoFeature::instance().install(runtime);
    }
} // namespace tol::features::criDvciIo
