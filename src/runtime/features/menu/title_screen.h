#pragma once

// =====================================================================================================
// FEATURE: In-game title menu ("TALES OF LEGENDIA" logo + PRESS START, then the start menu)
// =====================================================================================================
//
// Game stage
// ----------
// After the opening film the boot loader builds the title screen. The title/graphics thread is
// guest tid 6 (entry 0x00198F38, priority 25); it walks the service dispatcher slot 6
// (table 0x0049C6A0 slot 6 holds {0x00259500, 0} via FUN_00259500) which runs the stream/movie
// service body FUN_00259780 and the per-entry update FUN_00259848 -> FUN_002598E8.
//
// Two guest objects matter here:
//   * the movie-stage object 0x0063D890 (vtable 0x003D47D0). Its vtable slot +8 is the show/start
//     callback FUN_002062A0, which hands the scene manager (object+0x14) to FUN_003353C0. In the
//     port that callback is never dispatched, so the title chain never starts.
//   * the title-screen object (vtable 0x003DA320), stepped by FUN_00365630. Its phase word is
//     obj+0x70, sub-phase obj+0x74, result obj+0x80. Phase 1 -> FUN_00365700 (save-data probe),
//     3 -> FUN_00365CD0, 4 -> FUN_00365FD0.
//
// What this feature does
// ----------------------
//   TOL_TITLE_CHAIN=1   Queue FUN_003353C0(sceneManager) once when the film phase is active
//                       (tol::state::titlePhaseActive()), clearing manager+0x70/+0x74/+0x78 first
//                       (the port's allocator leftovers made FUN_003353C0 take neither branch),
//                       and record the thread that will sleep at manager+0x24 = 1.
//                       TOL_TITLE_CLEAR24=1 also clears the stream manager's busy word 0x003B9A34;
//                       TOL_TITLE_SEED24=1 seeds movie object 0x00B64A40 +0x4C = 3.
//   TOL_TITLE_RESUME6=1 Legacy post-film experiment: resume+wake tid 6 after a 600-frame countdown.
//   TOL_TITLE_WAKE=1    Per-VBlank pump (installed through the runtime's g_tolPerVBlankFn hook):
//                       while manager+0x24 is 1, wake the sleeping unit-start thread; otherwise
//                       resume tid 6 at the service loop head (0x00198FA0), wake it and raise its
//                       priority so it outranks tid 1, and optionally seed the movie object's
//                       +0x48/+0x4C to 4 (TOL_TITLE_SEED4=1) as the reference title state has.
//   TOL_PAD_INJECT=1    Mirror the live host pad mask ps2PadHeldMask() into the guest's cached pad
//                       word 0x00496AD0 every VBlank (default on; TOL_PAD_INJECT=0 opts out). The
//                       PRESS START node FUN_002055B0 tests FUN_00153010(0) & 8 (PAD_START) on that
//                       word; without the refresh it stays 0 and the node always times out. Press
//                       Start on the controller to continue.
//   TOL_TITLE_AFTER_EOF=1 (in shared state) wait for the real host-movie EOF before starting.
//
// Decoupling
// ----------
// The feature registers its own guest-frame-start hook (tol::state::addGuestFrameStartHook) during
// install(); tol_overrides.cpp does not contain title/title-menu branches. The in-game menu's
// "drawn" state is owned by this module and read through isMenuActive().
//
// Diagnostics in this feature (all default off; they wrap the real functions)
// ----------------------------------------------------------------------------
//   TOL_TRACE_SVC6=1     Wrap FUN_00259500 (service slot 6) and print gate words 0x003B9A20 /
//                        0x003B9A0C and the return value when they change.
//   TOL_TRACE_TITLE=1    Wrap the stream service FUN_00259780, the entry walker FUN_00259848,
//                        the per-entry work FUN_002598E8, FUN_002684C0 and FUN_00268570, printing the
//                        8-entry table at 0x003B9A10+0x6C (stride 0x2B8) and the object gates.
//   TOL_TRACE_TITLEENT=1 Wrap entity draw FUN_001EC150 and sprite builder FUN_00239D00 after the
//                        film to log the four title wrapper entities (from FUN_00305050): entity
//                        +0x40..+0x4C position, +0x50..+0x5C scale, +0x6E flags, +0x68 sprite;
//                        sprite +0x14..+0x1A rect, +0x1C..+0x1F RGBA, +0x20 texture, +0x24..+0x30 UVs;
//                        plus the VU0 q0/q3/q8 rows and scratchpad geometry context fields.
//   TOL_TRACE_TITLESCR=1 Wrap FUN_00365630 and print phase/sub-phase/result and the card counters at
//                        0x004E9144 / 0x004E914C.
//   TOL_DUMP_TITLE_VRAM_DIR=dir  Dump 4 MB of VRAM at title ticks 30/90/150 to title_vram_NNNN.bin.
//
// Suspend guard: the frame master FUN_00198D50 parks tid 6 at 0x00198DC4 every iteration, which
// would undo the VBlank wake before tid 6 runs a service; install() wraps SuspendIfActive
// (FUN_00199268) and skips exactly that call site while the title wake is active.

#include <cstdint>

class PS2Runtime;

namespace tol::features::titleScreen
{
    // True once the title start-menu entity (0x0063F970) has been drawn after the film while the
    // entity probe is installed (TOL_TRACE_TITLEENT=1). Owned by this module; no shared global.
    bool isMenuActive();

    // Installs the guest frame-start hook, per-VBlank title-wake/pad hook and all title probes,
    // then registers the frame hook. Call from tol::installOverrides() after loadELF().
    void install(PS2Runtime &runtime);
} // namespace tol::features::titleScreen
