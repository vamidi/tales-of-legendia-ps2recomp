#pragma once

// =====================================================================================================
// FEATURE: Native SIF RPC + the game's file server / ioman layer
// =====================================================================================================
//
// Game stage
// ----------
// The boot loader, DVCI/HTCI file layer and CRI/ADXF streaming run before and during the opening film.
// The game statically links its own libsif (sceSifBindRpc 0x00118448, sceSifCallRpc 0x00118628), which
// normally sends a SIF command to the IOP and blocks on a semaphore until the IOP replies. This runtime
// has no IOP command channel behind the register file, so those calls are answered synchronously here
// with the runtime's own SIF services (ps2_syscalls::SifBindRpc / SifCallRpc / SifLoadModule).
//
// Services answered by sid
// ------------------------
//   0x80000006  loadfile      fn 0xFF returns "3000"; other fns load a module from guest memory.
//   0x80000597  game file     fn 0 opens a path, replies {handle, size} at the request; handles are
//                             sector bases (gGameFileHandle), stride 0x100000.
//   0x80000595  game data     fn 0xE state query; fn 1 read {handle(sector), blocks, buffer, ...,
//                             countOut}, completes in place and releases the I/O mutex at 0x00385228.
//   0x90000200  IxAudio       fn 0x002/0x400/0x408/0x422 return handles so SJX/CRI init completes.
//   0x80000001  ioman         fn 0xFF returns "3000" and delivers SIF cmd 0x80000013; fn 0/1/2/4
//                             open/close/read/lseek are completed synchronously (result at request+4,
//                             semaphore signalled).
//
// Guest objects and fields
// ------------------------
//   0x00117AA8  guest SIF receive-command handler (registered by the game's sceSifInit);
//               runtime->lookupFunction(0x00117AA8) is invoked with a packet in the receive buffer
//   0x003DED98  receive-buffer pointer written by sceSifInit (0 = SIF layer not up)
//   0x00385228  game I/O mutex semaphore id (taken on open/read, released by completion)
//   0x00385234  game data busy flag (cleared on read completion)
//   0x003DBA80  game file client; 0x003863D0 file data client
//
// End-callback handling
// ---------------------
// The guest's li sif ABI passes the RPC end function in $t3 (and the end parameter on the stack). Because
// the native replacement answers inline, the normal libsif reply path never runs, so the end function is
// queued as a GuestInvocationKind::RpcCallback after the body. The libcdvd async read end function
// 0x001016D0 also clears the pending flag at 0x00385234.
//
// Environment switches
// --------------------
//   TOL_TRACE_RPC=1        Log bind/call, loadfile, ioman, IxAudio replies and end-function candidates.
//   TOL_TRACE_FILEIO=1     Log game-file/ioman opens, reads, seeks and game data reads.
//   TOL_TRACE_DVCI=1       Log rejected game-file read sectors.
//   TOL_TRACE_FILEIO_TIME=1 Log per-read timings for game data reads.
//   TOL_TRACE_IXAUDIO=1    Log the first 40 IxAudio call payload words.

#include <cstdint>

class PS2Runtime;

namespace tol::features::sifRpcFileServer
{
    // Number of game-data reads completed so far (gameFileRead). Used by the CRI/ADXF timing probes.
    uint32_t gameFileReadCount();

    // Replaces the guest's libsif bind/call entry points with the runtime's SIF services and installs
    // the inline file server / ioman handlers. Call from tol::installOverrides() after loadELF().
    void install(PS2Runtime &runtime);
} // namespace tol::features::sifRpcFileServer
