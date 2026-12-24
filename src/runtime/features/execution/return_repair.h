#pragma once

// =====================================================================================================
// EXECUTION: return-address repairs for the film-end / title-menu and service-pump paths
// =====================================================================================================
//
// Why this module exists
// ----------------------
// The dense corpus compiles each guest instruction row to one generated C++ function and resumes a
// preempted thread by dispatching its continuation row through the runtime's function table. The
// guest reuses stack slots at the top of the main EE stack (and in the CRI service pump frames), so
// an epilogue that reloads `$ra` from its frame can return to a small integer or a stale word when
// the thread is resumed mid-function. The thread then parks with a non-dispatchable pc and the
// title menu never appears.
//
// This feature owns the three repairs for that class:
//   * FUN_001A35F0's epilogue (film end): restore the single call site continuation 0x001A152C.
//   * FUN_00198260 / FUN_00198280 / FUN_00198210 (CRI/DVD service pump): restore each call site's
//     continuation when the loaded slot is not a dispatchable guest pc.
//   * FUN_00206080 and FUN_003350F0 (film-end movie-loader and GUI destructors), FUN_001AD2E8
//     (New Game transition event-table sweep), FUN_0019B978 (stream/event timer helper),
//     FUN_002151B8 (SIF/scheduler callback hook), FUN_001A1498 (stream/CRI per-frame dispatcher,
//     frame 0x30), FUN_001A9A08 (32-entry device callback sweep, frame 0x20) and FUN_0019BCA0
//     (CRI entry-table sweep, frame 0x20): shadow the entry `$ra` per thread and restore it when a
//     resumed continuation row completes with a bad pc or when the frame's own clobbered `$ra` slot
//     produces a non-dispatchable return. Several of these frames save `$ra` at the shared
//     top-of-stack slot 0x1FFFF30, so the shadow table is matched LIFO and recycles stale entries.
//
// All state lives in a single ReturnRepairFeature instance so the wrappers share one table and the
// module has no loose globals.

class PS2Runtime;

namespace tol::features::returnRepair
{
    // Installs the film-end, CRI-pump and shallow-destructor return repairs. Call from
    // tol::installOverrides() after loadELF() has populated the function table.
    void install(PS2Runtime &runtime);
} // namespace tol::features::returnRepair
