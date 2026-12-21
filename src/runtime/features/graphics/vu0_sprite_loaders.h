#pragma once

// =====================================================================================================
// FEATURE: VU0 sprite macro-mode loaders + VU0 data-memory seed
// =====================================================================================================
//
// Game stage
// ----------
// During the startup cards and the title screen, the sprite flush FUN_0015c2a0 calls the VU0 macro
// register loader 0x0015CB70 immediately before the vertex transform at 0x0015CCB0. Several helpers
// in the same sprite path read/write VU0 data memory through macro-mode `vlqi`/`vsqi` instructions.
//
// What is broken in the port (and what this feature fixes)
// --------------------------------------------------------
// The recompiled corpus emits macro-mode `vlqi`/`vsqi` as READ128/WRITE128 at `(vi & 0x3FF) << 4`,
// i.e. an EE address, but the hardware address is VU0 data memory (0x11004000 =
// PS2Memory::getVU0Data(), 256 qwords / 4096 bytes). Measured effect: the transform at 0x15CCB0
// receives an all-zero matrix (every vertex clamps, the sprite is culled) and the sprite updates land
// in low EE RAM instead of VU0 memory. These overrides perform the hardware access.
//
// Guest functions replaced
// ------------------------
//   0x0015CB70  spriteVu0Load11       `ctc2 zero,vi1` + 11 `vlqi.xyzw vf1..vf11,(vi1++)`
//   0x0015C740  spriteVu0WriteIndexed VU0[qword a1] = *(vec128*)a2
//   0x0015C760  spriteVu0ReadIndexed  *(vec128*)a2 = VU0[qword a1]
//   0x0015BF60  spriteVu0Matrix       compose the entity matrix with the pending clip vectors
//   0x0015C780  spriteVu0WriteBlock4  copy 4 qwords from a pointer into VU0 data memory
//   0x0015C7B0  spriteVu0ReadBlock4   copy 4 qwords from VU0 data memory into a pointer
//   0x0015BEE0  spriteVu0MatrixBEE0   q27..q30 = q19..q22 * q23..q26
//   0x0015C090  spriteVu0SetViewport  q9.xy/q10.xy = f12..f15
//
// Kept disabled until proven safe (the 2D title sprite path does not need them):
// 0x0015BFF0 spriteVu0MatrixBFF0, 0x0015C6E0/700/720 spriteVu0SetLaneX/Y/Z,
// 0x0015C7F0 spriteVu0MoveBlock4, 0x00104510/550 spriteVu0Write/ReadOneQword.
//
// Environment switches
// --------------------
//   TOL_VU0_LOCAL=0        Disable the data-memory overrides (0x15C740/0x15C760/0x15BF60/...) for an
//                          A/B run. 0x15CB70 is still installed.
//   TOL_TRACE_VU0MEM=1     Dump the first 12 qwords of VU0 data memory once at the first 0x15CB70 call.
//   TOL_VU0_SEED=<path>    Load a 4096-byte reference VU0 data-memory image (captured from PCSX2 at
//                          the logo-card flush) into VU0 data memory. Kept as a file so no game data
//                          lives in the source tree; nothing in the game's EE code writes that memory.

class PS2Runtime;

namespace tol::features::vu0SpriteLoaders
{
    // Installs the VU0 macro-mode loader overrides and, when TOL_VU0_SEED is set, loads the VU0 data
    // memory seed. Call from tol::installOverrides() after loadELF() has populated the function table.
    void install(PS2Runtime &runtime);
} // namespace tol::features::vu0SpriteLoaders
