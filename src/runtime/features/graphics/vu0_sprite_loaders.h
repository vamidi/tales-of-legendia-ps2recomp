#pragma once

// =====================================================================================================
// FEATURE: VU0 sprite macro-mode loaders + VU0 data-memory seed
// =====================================================================================================
//
// Game stage
// ----------
// During the startup cards, the title screen and the New Game intro / storm deck sprites, the
// renderer calls a family of VU0 macro-mode helper functions that load the sprite transform matrix
// and vectors from VU0 data memory into VU0 registers and copy/compose 4x4 matrices there.
//
// What is broken in the port (and what this feature fixes)
// --------------------------------------------------------
// The recompiled corpus emits macro-mode `vlqi`/`vsqi` as READ128/WRITE128 at `(vi & 0x3FF) << 4`,
// i.e. an EE address, but the hardware address is VU0 data memory (0x11004000 =
// PS2Memory::getVU0Data(), 256 qwords / 4096 bytes). Measured effect: the transform at 0x15CCBC
// receives an all-zero matrix (every vertex clamps, the sprite is culled), the sprite matrix helpers
// read/write the wrong memory and the sprite updates land in low EE RAM instead of VU0 memory.
// These overrides perform the hardware access.
//
// Guest functions replaced
// ------------------------
//   0x0015CB70  spriteVu0Load        loader entry 0x15CB70 (vf1..vf11 = q0..q10)
//   0x0015CBB0  spriteVu0Load        loader entry 0x15CBB0 (vf1..vf15 = q0..q14)
//   0x0015CC00  spriteVu0Load        loader entry 0x15CC00 (vf1..vf11 = q0..q10, vf16..vf19 = q15..q18)
//   0x0015CC50  spriteVu0Load        loader entry 0x15CC50 (vf1..vf19 = q0..q18)
//   0x0015C740  spriteVu0WriteIndexed VU0[qword a1] = *(vec128*)a2
//   0x0015C760  spriteVu0ReadIndexed  *(vec128*)a2 = VU0[qword a1]
//   0x0015BF60  spriteVu0Matrix       compose a pending clip vector block with an EE matrix
//   0x0015C780  spriteVu0WriteBlock4  copy 4 qwords from a pointer into VU0 data memory
//   0x0015C7B0  spriteVu0ReadBlock4   copy 4 qwords from VU0 data memory into a pointer
//   0x0015BEE0  spriteVu0MatrixBEE0   q27..q30 = q19..q22 * q23..q26
//   0x0015C090  spriteVu0SetViewport  q9.xy/q10.xy = f12..f15
//   0x0015BFF0  spriteVu0MatrixBFF0   q0..q3 = pending q27..q30 * matrix q43..q46
//   0x0015C6E0  spriteVu0SetLane X    store f12 into qword a1 .x
//   0x0015C700  spriteVu0SetLane Y    store f12 into qword a1 .y
//   0x0015C720  spriteVu0SetLane Z    store f12 into qword a1 .z
//   0x0015C7F0  spriteVu0MoveBlock4   q11..q14 = q35..q38
//   0x0015C830  spriteVu0MatrixC830   q11..q14 = q35..q38 * q31..q34
//   0x0015C8C0  spriteVu0MatrixC8C0   q11..q14 = q35..q38 * (q23..q26 * q31..q34)
//   0x0015C9B0  spriteVu0VectorCopyC9B0 q15..q18 = q39..q42
//   0x0015C9F0  spriteVu0MatrixC9F0   q15..q18 = q39..q42 * q31..q34 (4th column with $vf0)
//   0x0015CA80  spriteVu0MatrixCA80   q15..q18 = q39..q42 * (q23..q26 * q31..q34), 4th column $vf0
//   0x00104510  spriteVu0WriteOneQword write one qword to VU0 data memory (preserves $vi1/$vf1)
//   0x00104550  spriteVu0ReadOneQword  read one qword from VU0 data memory (preserves $vi1/$vf1)
//
// Environment switches
// --------------------
//   TOL_VU0_LOCAL=0        Disable the data-memory overrides (0x15C740/0x15C760/0x15BF60/...) for an
//                          A/B run. 0x15CB70 is still installed.
//   TOL_TRACE_VU0MEM=1     Dump the first 12 qwords of VU0 data memory once at the first loader call.
//   TOL_VU0_SEED=<path>    Load a 4096-byte reference VU0 data-memory image (captured from PCSX2 at
//                          the logo-card flush) into VU0 data memory. Kept as a file so no game data
//                          lives in the source tree.

class PS2Runtime;

namespace tol::features::vu0SpriteLoaders
{
    // Installs the VU0 macro-mode loader overrides and, when TOL_VU0_SEED is set, loads the VU0 data
    // memory seed. Call from tol::installOverrides() after loadELF() has populated the function table.
    void install(PS2Runtime &runtime);
}
