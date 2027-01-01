// Native SIF RPC and the game file server / ioman layer.
// See sif_rpc_file_server.h for the guest services, SIF ids and environment switches.

#include "sif_rpc_file_server.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2_syscalls.h"
#include "runtime/ee_scheduler.h"
#include "runtime/features/common/feature_state.h"
#include "runtime/tol_env.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern "C" void ps2_iop_register_guest_rpc(uint32_t sid, uint32_t function, uint32_t buffer, uint32_t gp);
extern "C" bool ps2_iop_has_guest_rpc(uint32_t sid);

namespace tol::features::sifRpcFileServer
{
    namespace
    {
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
    // The game's own sceSifRegisterRpc (libsif), used by its Sound Kit server (sid 0x90000302).
    // The runtime keeps the IOP->EE bridge registry in sync with it.
    constexpr uint32_t kGuestSifRegisterRpc = 0x00118900u;
    PS2Runtime::RecompiledFunction gGuestSifRegisterRpcOriginal = nullptr;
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
    constexpr int kMaxIomanFiles = 16;
    constexpr int kMaxRpcClients = 16;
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
    // Mutable file-server state shared by the open/read/stat handlers. Grouping it in one
    // struct keeps the handlers free of loose translation-unit globals.
    struct SifRpcFileServerState
    {
        uint32_t gameFileHandle[kMaxGameFiles] = {};
        std::FILE *gameFileStream[kMaxGameFiles] = {};
        uint64_t gameFileSize[kMaxGameFiles] = {};
        uint32_t gameFileReadCount = 0u;

        uint32_t ixAudioNextHandle = 1u;

        uint32_t iomanFd[kMaxIomanFiles] = {};
        std::FILE *iomanStream[kMaxIomanFiles] = {};
        uint64_t iomanSize[kMaxIomanFiles] = {};
        uint32_t iomanNextFd = 3u; // 0..2 are the standard streams

        uint32_t rpcClientAddr[kMaxRpcClients] = {};
        uint32_t rpcClientSid[kMaxRpcClients] = {};
        int rpcClientCount = 0;
    };
    SifRpcFileServerState gSifState;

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
        const bool trace = tol::env::present("TOL_TRACE_FILEIO");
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
            if (gSifState.gameFileHandle[i] == 0u)
            {
                gSifState.gameFileHandle[i] = static_cast<uint32_t>(i + 1) * kGameFileBaseStride;
                gSifState.gameFileStream[i] = stream;
                gSifState.gameFileSize[i] = 0u;
                if (std::fseek(stream, 0, SEEK_END) == 0)
                {
                    const long size = std::ftell(stream);
                    if (size > 0)
                        gSifState.gameFileSize[i] = static_cast<uint64_t>(size);
                }
                std::fseek(stream, 0, SEEK_SET);
                if (trace)
                    std::fprintf(stderr, "[fileio] gamefile open '%s' -> '%s' ok, %llu bytes (base sector 0x%X)\n",
                                 guestPath.c_str(), hostPath.c_str(),
                                 static_cast<unsigned long long>(gSifState.gameFileSize[i]), gSifState.gameFileHandle[i]);
                return gSifState.gameFileHandle[i];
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
            if (gSifState.gameFileHandle[i] == handle)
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

    // fn 1: {handle, blocks, buffer, info[0], info[1], info[2], desc, countOut}
    bool gameFileRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t request)
    {
        if (request == 0u)
            return false;
        const bool timing = tol::env::present("TOL_TRACE_FILEIO_TIME");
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
            if (gSifState.gameFileHandle[i] == 0u)
                continue;
            const uint32_t base = gSifState.gameFileHandle[i];
            const uint64_t sectors = (gSifState.gameFileSize[i] + 0x7FFu) >> 11;
            if (sector >= base && static_cast<uint64_t>(sector - base) < (sectors == 0u ? 1u : sectors))
            {
                slot = i;
                sectorOffset = sector - base;
                break;
            }
        }
        if (slot < 0 || buffer == 0u)
        {
            if (tol::env::present("TOL_TRACE_DVCI") || tol::env::present("TOL_TRACE_FILEIO"))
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
            gSifState.gameFileSize[slot] > offset ? static_cast<uint32_t>(gSifState.gameFileSize[slot] - offset) : 0u;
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
            if (std::fseek(gSifState.gameFileStream[slot], static_cast<long>(offset), SEEK_SET) != 0)
                return false;
            read = std::fread(data.data(), 1, size, gSifState.gameFileStream[slot]);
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
        ++gSifState.gameFileReadCount;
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
        if (tol::env::present("TOL_TRACE_FILEIO"))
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


    int iomanSlot(uint32_t fd)
    {
        for (int i = 0; i < kMaxIomanFiles; ++i)
        {
            if (gSifState.iomanFd[i] == fd)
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
                tol::state::hostMovieRequested.store(true, std::memory_order_relaxed);
            const std::string hostPath = guestPath.empty() ? std::string() : translatePs2Path(guestPath.c_str());
            std::FILE *stream = hostPath.empty() ? nullptr : std::fopen(hostPath.c_str(), "rb");
            if (stream != nullptr)
            {
                for (int i = 0; i < kMaxIomanFiles; ++i)
                {
                    if (gSifState.iomanFd[i] == 0u)
                    {
                        gSifState.iomanFd[i] = gSifState.iomanNextFd++;
                        gSifState.iomanStream[i] = stream;
                        gSifState.iomanSize[i] = 0u;
                        if (std::fseek(stream, 0, SEEK_END) == 0)
                        {
                            const long size = std::ftell(stream);
                            if (size > 0)
                                gSifState.iomanSize[i] = static_cast<uint64_t>(size);
                        }
                        std::fseek(stream, 0, SEEK_SET);
                        result = static_cast<int32_t>(gSifState.iomanFd[i]);
                        break;
                    }
                }
                if (result < 0)
                    std::fclose(stream);
            }
            if (tol::env::present("TOL_TRACE_FILEIO"))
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
                std::fclose(gSifState.iomanStream[slot]);
                gSifState.iomanFd[slot] = 0u;
                gSifState.iomanStream[slot] = nullptr;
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
                const size_t read = std::fread(data.data(), 1, size, gSifState.iomanStream[slot]);
                for (size_t i = 0; i < read; ++i)
                {
                    runtime->Store8(rdram, ctx, buffer + static_cast<uint32_t>(i), data[i]);
                }
                result = static_cast<int32_t>(read);
                if (tol::env::present("TOL_TRACE_FILEIO"))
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
            else if (tol::env::present("TOL_TRACE_FILEIO"))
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
                if (std::fseek(gSifState.iomanStream[slot], offset, origin) == 0)
                {
                    const long position = std::ftell(gSifState.iomanStream[slot]);
                    result = position < 0 ? -1 : static_cast<int32_t>(position);
                }
            }
            if (tol::env::present("TOL_TRACE_FILEIO"))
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

    void rememberRpcClient(uint32_t client, uint32_t sid)
    {
        for (int i = 0; i < gSifState.rpcClientCount; ++i)
        {
            if (gSifState.rpcClientAddr[i] == client)
            {
                gSifState.rpcClientSid[i] = sid;
                return;
            }
        }
        if (gSifState.rpcClientCount < kMaxRpcClients)
        {
            gSifState.rpcClientAddr[gSifState.rpcClientCount] = client;
            gSifState.rpcClientSid[gSifState.rpcClientCount] = sid;
            ++gSifState.rpcClientCount;
        }
    }

    uint32_t rpcClientSid(uint32_t client)
    {
        for (int i = 0; i < gSifState.rpcClientCount; ++i)
        {
            if (gSifState.rpcClientAddr[i] == client)
                return gSifState.rpcClientSid[i];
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
        static const bool enabled = tol::env::present("TOL_TRACE_RPC");
        return enabled;
    }

    bool korgBridgeEnabled()
    {
        static const bool enabled = [] {
            const char *value = std::getenv("TOL_KORG_BRIDGE");
            if (value == nullptr || *value == '\0')
                return false;
            const std::string text(value);
            return text == "1" || text == "native" || text == "on" || text == "true";
        }();
        return enabled;
    }

    void waitForGuestRpcRegistration(PS2Runtime *runtime, uint32_t sid);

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
        {
            uint32_t status = 0u;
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
        if (sid == kGameFileSid)
        {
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
                                         static_cast<uint32_t>(gSifState.gameFileSize[sizeSlot]));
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
        if (sid == kGameDataSid)
        {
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
                    reply = gSifState.ixAudioNextHandle++;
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
            if (tol::env::present("TOL_TRACE_IXAUDIO"))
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

        if (korgBridgeEnabled() && sid == 0x90000300u)
        {
            waitForGuestRpcRegistration(runtime, 0x90000302u);
        }
        ps2_syscalls::SifCallRpc(rdram, ctx, runtime);
    }

    // The PS2 ABI passes the eighth argument of sceSifCallRpc (the SIF RPC end
    // function) in $t3, with the end parameter as the first stack word. This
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

    // KORG (sid 0x90000300) binds the game's own Sound Kit server (sid 0x90000302) inside its
    // function 0 handler. That server is registered by the Sound Kit EE thread (0x00218908), which is
    // lower priority than the main thread and has not run yet when the first KORG call arrives. The
    // main thread is about to block in the native IOP call, so wait on the scheduler here until the
    // Sound Kit thread has registered; otherwise KORG's bind loop waits forever.
    struct GuestRpcWaiter
    {
        uint32_t sid = 0u;
        int sema = 0;
    };
    std::vector<GuestRpcWaiter> gGuestRpcWaiters;

    void waitForGuestRpcRegistration(PS2Runtime *runtime, uint32_t sid)
    {
        if (ps2_iop_has_guest_rpc(sid))
        {
            return;
        }
        EeScheduler &scheduler = runtime->eeScheduler();
        if (!scheduler.isExecutingGuest())
        {
            return;
        }
        const int sema = scheduler.createSemaphore(0, 1, 0u, 0u);
        if (sema <= 0)
        {
            return;
        }
        gGuestRpcWaiters.push_back(GuestRpcWaiter{sid, sema});
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!ps2_iop_has_guest_rpc(sid) && std::chrono::steady_clock::now() < deadline)
        {
            scheduler.waitSemaphore(sema);
        }
        std::erase_if(gGuestRpcWaiters,
                      [sema](const GuestRpcWaiter &waiter) { return waiter.sema == sema; });
        scheduler.deleteSemaphore(sema, true);
        if (traceRpcEnabled())
        {
            std::fprintf(stderr, "[rpc] waited for guest server sid=0x%08X -> %s\n", sid,
                         ps2_iop_has_guest_rpc(sid) ? "registered" : "TIMEOUT");
        }
    }

    void tolGameSifRegisterRpc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t sid = GPR_U32(ctx, 5);
        const uint32_t function = GPR_U32(ctx, 6);
        const uint32_t buffer = GPR_U32(ctx, 7);
        const uint32_t gp = GPR_U32(ctx, 28);
        ps2_iop_register_guest_rpc(sid, function, buffer, gp);
        if (traceRpcEnabled())
        {
            static uint32_t sLogs = 0u;
            if (sLogs < 32u)
            {
                ++sLogs;
                std::fprintf(stderr,
                             "[rpc] game register server sd=0x%08X sid=0x%08X handler=0x%08X buffer=0x%08X "
                             "gp=0x%08X\n",
                             GPR_U32(ctx, 4), sid, function, buffer, gp);
            }
        }
        if (gGuestSifRegisterRpcOriginal != nullptr)
        {
            gGuestSifRegisterRpcOriginal(rdram, ctx, runtime);
        }
        for (const GuestRpcWaiter &waiter : gGuestRpcWaiters)
        {
            if (waiter.sid == sid)
            {
                runtime->eeScheduler().signalSemaphore(waiter.sema, true);
            }
        }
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
        if (korgBridgeEnabled() && gGuestSifRegisterRpcOriginal == nullptr)
        {
            PS2Runtime::RecompiledFunction original = runtime.lookupFunction(kGuestSifRegisterRpc);
            if (original != nullptr)
            {
                gGuestSifRegisterRpcOriginal = original;
                runtime.replaceFunction(kGuestSifRegisterRpc, &tolGameSifRegisterRpc);
            }
            else
            {
                std::fprintf(stderr, "[rpc] sceSifRegisterRpc (0x%08X) is not in the function table\n",
                             kGuestSifRegisterRpc);
            }
        }
        std::fprintf(stderr, "[rpc] native SIF bind/call installed (0x%08X, 0x%08X)\n", kGuestSifBindRpc,
                     kGuestSifCallRpc);
    }
        class SifRpcFileServerFeature
        {
        public:
            static SifRpcFileServerFeature &instance()
            {
                static SifRpcFileServerFeature feature;
                return feature;
            }

            void install(PS2Runtime &runtime) { installSifRpcOverrides(runtime); }
        };
    } // namespace

    uint32_t gameFileReadCount()
    {
        return gSifState.gameFileReadCount;
    }

    void install(PS2Runtime &runtime)
    {
        SifRpcFileServerFeature::instance().install(runtime);
    }
} // namespace tol::features::sifRpcFileServer
