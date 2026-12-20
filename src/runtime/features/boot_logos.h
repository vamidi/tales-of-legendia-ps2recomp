#pragma once

// =====================================================================================================
// FEATURE: Boot logos (the three startup cards)
// =====================================================================================================
//
// Game stage
// ----------
// Right after crt0 / libc-init the boot loader runs three 2D logo cards in sequence, then the
// "NOW LOADING" card, then the opening movie:
//
//   unit 1 -> Namco          (FUN_00204240 called with mode 1)
//   unit 2 -> Moth / MelFes  (mode 2)
//   unit 3 -> Sofdec + IBM   (mode 3)
//
// The card node lives at guest address 0x0063D890. Its mode word is at node+0x14, the entity
// pointer at node+0x20, the sprite pointer at node+0x24 and the decompression target buffer at
// node+0x18. The card's compressed packet is LZSS-decompressed by the guest's own loader
// (FUN_001F8530) into node+0x18; the guest then uploads that packet as a texture and draws the
// panel with entity draw FUN_001EC150 and sprite quad builder FUN_00239D00.
//
// What is broken in the port (and what this feature fixes)
// --------------------------------------------------------
// The startup card node never runs its vtable slot-8 init (FUN_00204200), so node+0x18 stays 0
// and FUN_001F8530 tries to decompress the card packet to address 0x10. The reference runs that
// init from the entity walker (FUN_00151E90 -> *(tcb+0x1B0) -> slot 8) just before the slot-0xC
// entry. The heap layout is identical between the reference and the port (descriptor and object
// addresses match), so restoring the reference's destination buffer 0x014E29E0 lets the guest
// decompress its own packet: measured byte-for-byte, the texture ends up 100% visible.
//
// Environment switches
// --------------------
//   TOL_CARD_INIT_FIX=0   Disable the card-init fix (on by default). Any other value keeps it on.
//   TOL_TRACE_CARDSPR=1   Install the opt-in sprite/entity draw probes below.
//
// Diagnostics in this feature (TOL_TRACE_CARDSPR=1, default off)
// --------------------------------------------------------------
// At the draw functions the probe prints the sprite fields (+0x14/+0x16 top-left, +0x18/+0x1A
// size, +0x1C..+0x1F RGBA, +0x20 texture object, +0x24..+0x30 UVs), the entity fields (+0x40..+0x4C
// position, +0x50..+0x5C scale, +0x5C opacity, +0x6E flags, +0x68 sprite) and the VU0 macro/transform
// registers (VF8, q0, q3, q7, q8) so a wrong pose/texture can be attributed to the guest fields or
// to stale VU0 data. It wraps, never replaces, the real function.

class PS2Runtime;

namespace tol::features::bootLogos
{
    // Installs the startup-card fix (TOL_CARD_INIT_FIX, on by default) and, when TOL_TRACE_CARDSPR=1,
    // the card draw probes. Call from tol::installOverrides() after loadELF() has populated the
    // function table.
    void install(PS2Runtime &runtime);
} // namespace tol::features::bootLogos
