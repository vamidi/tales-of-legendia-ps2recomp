#pragma once

// =====================================================================================================
// FEATURE: Host pad -> game input layer bridge
// =====================================================================================================
//
// Game stage
// ----------
// The game statically links its own pad library and updates its two controller port blocks every
// frame in FUN_00152B70, called from FUN_00165AD0 (frame update) and FUN_00206310 (movie stage).
// Each port block lives at 0x004969C0 + port * 0x1C0:
//   +0x108  held buttons       (read through FUN_00152FF0(port))
//   +0x10C  previous held      (last frame's held word)
//   +0x110  pressed edge       (held & ~previous, read through FUN_00153010(port))
//   +0x114  released edge      (~held & previous)
//
// Why this module exists
// ----------------------
// The game's libpad device read (FUN_0012E968 / FUN_0012EA40) returns no controller in the port, so
// FUN_00152B70 recomputes the port blocks from zero every frame. Writing the cached words from a
// title-screen probe only worked until the next frame. This feature wraps FUN_00152B70, calls the
// real body, and then replaces port 0's held/previous/pressed/released words from the host pad
// state (ps2PadHeldMask()) so every reader - title PRESS START and in-game menus alike - sees the
// same per-frame recomputed input state. The held word uses the game's own output encoding:
// FUN_00152B70 swaps the Cross/Circle bits and ORs in the logical bits (0x10000 / 0x20000), so the
// bridge reproduces that mapping. The rest of the game's input processing (analog fields, repeat
// state, port 1) is left untouched.
//
// Environment switches
// --------------------
//   TOL_PAD_INJECT=0   Disable the host pad bridge (any value starting 0/n/N/f/F disables it).

class PS2Runtime;

namespace tol::features::padInput
{
    // Wraps the game's per-frame input update (FUN_00152B70) and injects host pad state into port 0.
    // Call from tol::installOverrides() after loadELF() has populated the function table.
    void install(PS2Runtime &runtime);
} // namespace tol::features::padInput
