#pragma once

// =====================================================================================================
// FEATURE: DVCI / ADXF / CRI I/O probes and fixes
// =====================================================================================================
//
// Game stage
// ----------
// The boot loader starts six AFS loads with FUN_001664d0 and waits on the DVCI poll:
//
//     while (FUN_00196460(i) != 3) FUN_0019a080();     // FUN_0019a080 is the CRI I/O pump
//
// Each load is served by the DVCI handle table (0x00390738 stride 0x44), the CRI handle table at
// 0x003A7FB0 (32 records, stride 0x238), the ADXF stream table (0x0039E848 stride 0x60) and the CRI
// file device (device-handle + 0x08 = size in sectors, + 0x0C = position). The whole screen advance
// depends on the poll reaching state 3.
//
// What is broken in the port (and what this feature fixes)
// --------------------------------------------------------
//   1. DVCI completion (dvciCompletionFix, unconditional): FUN_00196460 parses the AFS extent table
//      and is supposed to return 3 when handle[8] <= progress. For small tables (MOVIE.AFS: 22
//      entries, blocks=1) the recompiled flow falls through to the next-read path and returns the
//      idle stream state (0) without calling FUN_001963a8. Once progress >= request count, finish
//      the load the way FUN_001963a8 does and report done.
//   2. CRI pump placement (pumpRegisterProbe, unconditional): FUN_001982a0 registers slot 5 =
//      FUN_00198210 (SJRBF-only) on the threaded path, while the loading loop busy-waits and never
//      yields to the worker. Replace slot 5's registration with the full main-thread pump
//      FUN_00198230 (FUN_00198260 + FUN_00198280 CRI server + FUN_00198210); the re-entrancy guard
//      DAT_00393208 keeps a live worker safe.
//
// Guest objects and fields
// ------------------------
//   0x003910A4  progress: entry index inside the current request
//   0x003910A8  CRI handle record serving the request
//   0x003910AC  load index i in flight (-1 = idle)
//   0x003910B0  read buffer; 0x003910B4 = block count
//   0x00390B78  per-index request records
//   0x00390B78 / 0x00390738 / 0x003A7FB0 / 0x003B1998 / 0x003B199C  tables
//   0x00393208  pump re-entrancy guard; 0x0039E838 ABXR gate; 0x0039EE48 MAP.AFS stream
//   0x00196460  DVCI completion poll (wrapped by dvciCompletionFix, then the trace probe)
//   0x001B7378  pump registrar (wrapped by pumpRegisterProbe)
//
// Environment switches
// --------------------
//   TOL_TRACE_DVCI=1       Install the DVCI/ADXF/CRI diagnostic probes (poll, error print, start,
//                          ADXF step/read/arm, CRI read, game read, pump health, device status/read).
//   TOL_TRACE_CRI_TIME=1   CPU vs wall time for CRI state machine FUN_001AB4F8 plus ADXF steps per read.
//   TOL_CRI_IO_LATENCY=1   Hold one completed device read one pump so the tick can observe state 3
//                          (the synchronous file RPC otherwise skips it inside one cycle).
//   TOL_DUMP_VRAM=<path>   At pump call 60/2000 dump the script window (0x01520000) and load dest
//                          (0x005C64C0) next to the named path.

class PS2Runtime;

namespace tol::features::criDvciIo
{
    // Installs the DVCI completion fix, the CRI pump placement fix and the opt-in DVCI/ADXF/CRI
    // probes. Call from tol::installOverrides() after loadELF() has populated the function table.
    void install(PS2Runtime &runtime);
} // namespace tol::features::criDvciIo
