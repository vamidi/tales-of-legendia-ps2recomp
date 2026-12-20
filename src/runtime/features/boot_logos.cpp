// Boot logos feature: the three startup cards (Namco / Moth / Sofdec+IBM).
// See boot_logos.h for the game stage, guest object layout and environment switches.

#include "boot_logos.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/features/feature_state.h"
#include "runtime/tol_env.h"

#include <cstdio>
#include <cstring>

namespace tol::features::bootLogos
{
    namespace
    {
        // ---------------------------------------------------------------------------------------------
        // CARD INIT FIX (on by default, TOL_CARD_INIT_FIX=0 disables)
        // ---------------------------------------------------------------------------------------------
        // Guest entry 0x00204240 is the startup card node's entry (the boot loader's "unit" step).
        // Wrapping it lets us inspect/patch the node before the guest body runs.
        //
        // Node layout (guest address 0x0063D890 in the reference and the port):
        //   +0x14  mode      1=Namco, 2=Moth, 3=Sofdec/IBM
        //   +0x18 dest       buffer the compressed card packet is decompressed into; stays 0 in the
        //                    port because the vtable slot-8 init (FUN_00204200) is not dispatched
        //   +0x20 entity     entity pointer (see cardEntityDrawProbe)
        //   +0x24 sprite     sprite pointer (see cardSpriteProbe)
        constexpr uint32_t kCardEntryPc = 0x00204240u;
        // Reference destination for the decompressed packet. Measured byte-for-byte identical to
        // what the guest's own FUN_001F8530 produces; the heap layout matches PCSX2, so this fixed
        // address is valid in the port as well.
        constexpr uint32_t kCardDataDest = 0x014E29E0u;

        PS2Runtime::RecompiledFunction gCardEntryPrev = nullptr; // original 0x204240 body
        uint32_t gCardInitFixes = 0u;                            // how many times the fix fired (capped log)

        // ---------------------------------------------------------------------------------------------
        // CARD SPRITE SOURCE PROBE (TOL_TRACE_CARDSPR=1) - diagnostic only.
        // ---------------------------------------------------------------------------------------------
        // The startup panel is drawn by the sprite quad routine FUN_00239D00 (sprite vtable
        // [0x3D4CA0]+0x14), which builds its GS primitive from the sprite object:
        //   +0x14/+0x16  top-left x/y (16-bit)
        //   +0x18/+0x1A  width/height (16-bit)
        //   +0x1C..+0x1F RGBA (8-bit each)
        //   +0x20        texture object pointer (-> TEX0 upload)
        //   +0x24..+0x30 UV coordinates
        // The card node 0x0063D890 points at the entity at +0x20 and the sprite at +0x24. The entity
        // draw routine FUN_001EC150 multiplies the sprite alpha by VU0 macro colour VF8 and the
        // entity fields:
        //   +0x40..+0x4C position x/y/z/w (floats)
        //   +0x50..+0x5C scale x/y/z and opacity (floats)
        //   +0x68        sprite pointer
        //   +0x6E        flags (16-bit)
        //   +0x10..+0x4F 4x4 transform matrix (floats, printed by the [cardmtx] line)
        // Printing both sides at the draw says whether a wrong pose/alpha is baked into the guest
        // fields or arrives in VU0 (VF8, q0/q3/q7/q8 rows in VU0 data memory).
        PS2Runtime::RecompiledFunction gCardSprPrev = nullptr;     // original 0x239D00 sprite builder
        PS2Runtime::RecompiledFunction gCardEntDrawPrev = nullptr; // original 0x1EC150 entity draw
        uint32_t gCardSprLogs = 0u;                                // [cardspr] log counter (limit 120)
        uint32_t gCardEntDrawLogs = 0u;                            // [cardent] log counter (limit 120)

        // Reads an IEEE-754 guest float through the runtime's guarded guest-memory accessor (never
        // dereferences a guest pointer directly). Shared by both card draw probes.
        float readGuestFloat(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t address)
        {
            const uint32_t bits = runtime->Load32(rdram, ctx, address);
            float value = 0.0f;
            std::memcpy(&value, &bits, 4u);
            return value;
        }

        // Wrapper around FUN_00239D00: logs card-sprite draws and then calls the real function.
        void cardSpriteProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static const bool sEnv = tol::env::present("TOL_TRACE_CARDSPR");
            if (sEnv && gCardSprLogs < 120u)
            {
                // a0 = sprite object pointer. Only log draws of the boot-card node's own sprite.
                const uint32_t sprite = GPR_U32(ctx, 4);
                const uint32_t nodeSprite = runtime->Load32(rdram, ctx, 0x0063D890u + 0x24u);
                if (sprite == nodeSprite)
                {
                    ++gCardSprLogs;
                    const uint32_t entity = runtime->Load32(rdram, ctx, 0x0063D890u + 0x20u);
                    // $gp-0x7A04 (i.e. [$gp + 0xFFFF85FC]) holds the GFX context pointer; it lives in
                    // the scratchpad (0x70000000..0x70003FFF), with loader/xform pointers at +0x1248/
                    // +0x124C.
                    const uint32_t gfxCtx = runtime->Load32(rdram, ctx, GPR_U32(ctx, 28) + 0xFFFF85FCu);
                    const bool gfxInScratchpad = gfxCtx >= 0x70000000u && gfxCtx < 0x70004000u;
                    const uint32_t loader =
                        gfxInScratchpad ? runtime->Load32(rdram, ctx, gfxCtx + 0x1248u) : 0u;
                    const uint32_t transform =
                        gfxInScratchpad ? runtime->Load32(rdram, ctx, gfxCtx + 0x124Cu) : 0u;
                    // VU0 data memory: q0 at +0x00, q3 at +0x30, q7 at +0x70, q8 at +0x80.
                    const uint8_t *vu0 = runtime->memory().getVU0Data();
                    uint32_t q0[4] = {}, q3[4] = {}, q7[4] = {}, q8[4] = {};
                    if (vu0 != nullptr)
                    {
                        std::memcpy(q0, vu0 + 0x00u, 16u);
                        std::memcpy(q3, vu0 + 0x30u, 16u);
                        std::memcpy(q7, vu0 + 0x70u, 16u);
                        std::memcpy(q8, vu0 + 0x80u, 16u);
                    }
                    const int32_t spriteX = static_cast<int32_t>(runtime->Load16(rdram, ctx, sprite + 0x14u));
                    const int32_t spriteY = static_cast<int32_t>(runtime->Load16(rdram, ctx, sprite + 0x16u));
                    const int32_t spriteW = static_cast<int32_t>(runtime->Load16(rdram, ctx, sprite + 0x18u));
                    const int32_t spriteH = static_cast<int32_t>(runtime->Load16(rdram, ctx, sprite + 0x1au));
                    std::fprintf(stderr,
                                 "[cardspr] #%u spr=0x%08X xywh=%d,%d,%d,%d rgba=%u,%u,%u,%u tex=0x%08X "
                                 "u=%u,%u,%u,%u | ent=0x%08X pos=(%.2f,%.2f,%.2f,%.2f) "
                                 "scale=(%.3f,%.3f,%.3f) op=%.3f | gfx=0x%08X loader=0x%08X xform=0x%08X | "
                                 "q0=%08X,%08X,%08X,%08X q3=%08X,%08X,%08X,%08X q7=%08X,%08X,%08X,%08X "
                                 "q8=%08X,%08X,%08X,%08X\n",
                                 gCardSprLogs, sprite, spriteX, spriteY, spriteW, spriteH,
                                 runtime->Load8(rdram, ctx, sprite + 0x1cu),
                                 runtime->Load8(rdram, ctx, sprite + 0x1du),
                                 runtime->Load8(rdram, ctx, sprite + 0x1eu),
                                 runtime->Load8(rdram, ctx, sprite + 0x1fu),
                                 runtime->Load32(rdram, ctx, sprite + 0x20u),
                                 runtime->Load32(rdram, ctx, sprite + 0x24u),
                                 runtime->Load32(rdram, ctx, sprite + 0x28u),
                                 runtime->Load32(rdram, ctx, sprite + 0x2cu),
                                 runtime->Load32(rdram, ctx, sprite + 0x30u), entity,
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x40u),
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x44u),
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x48u),
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x4cu),
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x50u),
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x54u),
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x58u),
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x5cu),
                                 gfxCtx, loader, transform,
                                 q0[0], q0[1], q0[2], q0[3], q3[0], q3[1], q3[2], q3[3],
                                 q7[0], q7[1], q7[2], q7[3], q8[0], q8[1], q8[2], q8[3]);
                }
            }
            if (gCardSprPrev != nullptr)
                gCardSprPrev(rdram, ctx, runtime);
        }

        // Wrapper around FUN_001EC150: logs the boot-card entity state and its VU0 VF8 before
        // delegating to the real entity draw.
        void cardEntityDrawProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static const bool sEnv = tol::env::present("TOL_TRACE_CARDSPR");
            if (sEnv && gCardEntDrawLogs < 120u)
            {
                const uint32_t entity = GPR_U32(ctx, 4);
                const uint32_t nodeEntity = runtime->Load32(rdram, ctx, 0x0063D890u + 0x20u);
                if (entity == nodeEntity)
                {
                    ++gCardEntDrawLogs;
                    alignas(16) float vf8[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    std::memcpy(vf8, &ctx->vu0_vf[8], 16u);
                    std::fprintf(stderr,
                                 "[cardent] #%u ent=0x%08X pos=(%.2f,%.2f,%.2f,%.2f) "
                                 "scale=(%.3f,%.3f,%.3f) op=%.3f flags=0x%04X | "
                                 "vf8=(%.3f,%.3f,%.3f,%.3f) sprite=0x%08X\n",
                                 gCardEntDrawLogs, entity,
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x40u),
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x44u),
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x48u),
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x4cu),
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x50u),
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x54u),
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x58u),
                                 readGuestFloat(runtime, rdram, ctx, entity + 0x5cu),
                                 runtime->Load16(rdram, ctx, entity + 0x6eu),
                                 vf8[0], vf8[1], vf8[2], vf8[3],
                                 runtime->Load32(rdram, ctx, entity + 0x68u));
                    // Periodically print the entity's 4x4 matrix (+0x10..+0x4F) next to the card node's
                    // first 0x40 bytes so transforms can be compared against the reference dump.
                    if ((gCardEntDrawLogs <= 4u) || (gCardEntDrawLogs % 10u) == 0u)
                    {
                        std::fprintf(stderr, "[cardmtx] #%u", gCardEntDrawLogs);
                        for (uint32_t offset = 0x10u; offset < 0x50u; offset += 4u)
                            std::fprintf(stderr, " %g",
                                         readGuestFloat(runtime, rdram, ctx, entity + offset));
                        std::fprintf(stderr, " | node:");
                        for (uint32_t offset = 0x00u; offset < 0x40u; offset += 4u)
                            std::fprintf(stderr, " %08X",
                                         runtime->Load32(rdram, ctx, 0x0063D890u + offset));
                        std::fprintf(stderr, "\n");
                    }
                }
            }
            if (gCardEntDrawPrev != nullptr)
                gCardEntDrawPrev(rdram, ctx, runtime);
        }

        // Restores the reference decompression buffer (0x014E29E0) on the card node when the
        // guest left node+0x18 at 0, and logs the first eight fixes for boot-loader comparison.
        void restoreCardDataDestination(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t node)
        {
            if (node < 0x00100000u || node + 0x1Cu >= PS2_RAM_SIZE)
                return;
            if (runtime->Load32(rdram, ctx, node + 0x18u) != 0u)
                return;

            runtime->Store32(rdram, ctx, node + 0x18u, kCardDataDest);
            if (++gCardInitFixes > 8u)
                return;

            // Boot-loader bookkeeping for the log only: the real loader state address is captured
            // by the loader-loop probe (FUN_00204690's own argument); 0x63E3D0 is the app job.
            const uint32_t stateAddr = tol::state::loaderStateAddr.load(std::memory_order_relaxed);
            const uint32_t loaderState = stateAddr != 0u ? runtime->Load32(rdram, ctx, stateAddr) : 0u;
            const uint32_t appBusy = runtime->Load8(rdram, ctx, 0x0063E3D0u + 0x08u);
            std::fprintf(stderr,
                         "[cardinit] node=0x%08X mode=%u dest 0 -> 0x%08X stateAddr=0x%08X "
                         "loaderState=%u appBusy=%u\n",
                         node, runtime->Load32(rdram, ctx, node + 0x14u), kCardDataDest, stateAddr,
                         loaderState, static_cast<unsigned>(appBusy));
        }

        // Replacement body for guest entry 0x00204240: applies the card-init fix above and then runs
        // the real guest card entry (decompression + draw).
        void cardEntryOverride(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            restoreCardDataDestination(runtime, rdram, ctx, GPR_U32(ctx, 4));
            if (gCardEntryPrev != nullptr)
                gCardEntryPrev(rdram, ctx, runtime);
        }

        // Installs the card-init wrapper unless TOL_CARD_INIT_FIX=0 opted out.
        void installCardInitFix(PS2Runtime &runtime)
        {
            if (tol::env::str("TOL_CARD_INIT_FIX") == "0")
                return;

            PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(kCardEntryPc);
            if (prev == nullptr)
            {
                std::fprintf(stderr, "[cardinit] 0x%08X missing from the function table\n", kCardEntryPc);
                return;
            }
            gCardEntryPrev = prev;
            runtime.replaceFunction(kCardEntryPc, &cardEntryOverride);
            std::fprintf(stderr, "[cardinit] card entry wrapper installed (TOL_CARD_INIT_FIX)\n");
        }

        // Wraps one guest function with a probe, keeping the original body in `previous`.
        void installProbe(PS2Runtime &runtime, uint32_t pc, PS2Runtime::RecompiledFunction &previous,
                          PS2Runtime::RecompiledFunction replacement, const char *label)
        {
            PS2Runtime::RecompiledFunction original = runtime.lookupFunction(pc);
            if (original == nullptr)
                return;
            previous = original;
            runtime.replaceFunction(pc, replacement);
            std::fprintf(stderr, "[cardspr] probe installed on 0x%08X (%s)\n", pc, label);
        }

        // Installs the optional card draw diagnostics (TOL_TRACE_CARDSPR=1).
        void installCardDrawProbes(PS2Runtime &runtime)
        {
            if (!tol::env::present("TOL_TRACE_CARDSPR"))
                return;
            installProbe(runtime, 0x00239D00u, gCardSprPrev, &cardSpriteProbe, "sprite");
            installProbe(runtime, 0x001EC150u, gCardEntDrawPrev, &cardEntityDrawProbe, "entity");
        }
    } // namespace

    void install(PS2Runtime &runtime)
    {
        installCardInitFix(runtime);
        installCardDrawProbes(runtime);
    }
} // namespace tol::features::bootLogos
