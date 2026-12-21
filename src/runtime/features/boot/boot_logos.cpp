// Boot logos feature: the three startup cards (Namco / Moth / Sofdec+IBM).
// See boot_logos.h for the game stage, guest object layout and environment switches.

#include "boot_logos.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/features/common/feature_state.h"
#include "runtime/tol_env.h"

#include <cstdio>
#include <cstring>

namespace tol::features::bootLogos
{
    namespace
    {
        // Guest entry 0x00204240 is the startup card node's entry (the boot loader's "unit" step).
        // Node layout (guest address 0x0063D890 in the reference and the port):
        //   +0x14  mode      1=Namco, 2=Moth, 3=Sofdec/IBM
        //   +0x18 dest       buffer the compressed card packet is decompressed into; stays 0 in the
        //                    port because the vtable slot-8 init (FUN_00204200) is not dispatched
        //   +0x20 entity     entity pointer (see cardEntityDrawProbe)
        //   +0x24 sprite     sprite pointer (see cardSpriteProbe)
        constexpr uint32_t kCardEntryPc = 0x00204240u;
        constexpr uint32_t kCardSpriteBuilderPc = 0x00239D00u;
        constexpr uint32_t kCardEntityDrawPc = 0x001EC150u;
        constexpr uint32_t kCardNode = 0x0063D890u;
        constexpr uint32_t kCardSpriteOffset = 0x24u;
        constexpr uint32_t kCardEntityOffset = 0x20u;
        // Reference destination for the decompressed packet. Measured byte-for-byte identical to
        // what the guest's own FUN_001F8530 produces; the heap layout matches PCSX2, so this fixed
        // address is valid in the port as well.
        constexpr uint32_t kCardDataDest = 0x014E29E0u;
        constexpr uint32_t kAppJobObject = 0x0063E3D0u;
        constexpr uint32_t kMaxProbeLogs = 120u;

        class BootLogosFeature
        {
        public:
            static BootLogosFeature &instance()
            {
                static BootLogosFeature feature;
                return feature;
            }

            void install(PS2Runtime &runtime)
            {
                installCardInitFix(runtime);
                installCardDrawProbes(runtime);
            }

        private:
            PS2Runtime::RecompiledFunction cardEntryPrev_ = nullptr;
            PS2Runtime::RecompiledFunction cardSpritePrev_ = nullptr;
            PS2Runtime::RecompiledFunction cardEntityDrawPrev_ = nullptr;
            uint32_t cardInitFixes_ = 0u;
            uint32_t cardSpriteLogs_ = 0u;
            uint32_t cardEntityDrawLogs_ = 0u;

            // Reads an IEEE-754 guest float through the runtime's guarded guest-memory accessor (never
            // dereferences a guest pointer directly).
            static float readGuestFloat(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t address)
            {
                const uint32_t bits = runtime->Load32(rdram, ctx, address);
                float value = 0.0f;
                std::memcpy(&value, &bits, 4u);
                return value;
            }

            // ---- CARD INIT FIX (on by default, TOL_CARD_INIT_FIX=0 disables) ---------------------
            // The startup card node never runs its vtable slot-8 init (FUN_00204200), so node+0x18
            // stays 0 and FUN_001F8530 tries to decompress the card packet to address 0x10. Restore the
            // reference's destination buffer when the guest left it at 0.
            void restoreCardDataDestination(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx,
                                            uint32_t node)
            {
                if (node < 0x00100000u || node + 0x1Cu >= PS2_RAM_SIZE)
                    return;
                if (runtime->Load32(rdram, ctx, node + 0x18u) != 0u)
                    return;

                runtime->Store32(rdram, ctx, node + 0x18u, kCardDataDest);
                if (++cardInitFixes_ > 8u)
                    return;

                // Boot-loader bookkeeping for the log only: the real loader state address is captured
                // by the loader-loop probe (FUN_00204690's own argument).
                const uint32_t stateAddr = tol::state::loaderStateAddr.load(std::memory_order_relaxed);
                const uint32_t loaderState = stateAddr != 0u ? runtime->Load32(rdram, ctx, stateAddr) : 0u;
                const uint32_t appBusy = runtime->Load8(rdram, ctx, kAppJobObject + 0x08u);
                std::fprintf(stderr,
                             "[cardinit] node=0x%08X mode=%u dest 0 -> 0x%08X stateAddr=0x%08X "
                             "loaderState=%u appBusy=%u\n",
                             node, runtime->Load32(rdram, ctx, node + 0x14u), kCardDataDest, stateAddr, loaderState,
                             static_cast<unsigned>(appBusy));
            }

            // Replacement body for guest entry 0x00204240: applies the card-init fix above and then runs
            // the real guest card entry (decompression + draw).
            void onCardEntry(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                restoreCardDataDestination(runtime, rdram, ctx, GPR_U32(ctx, 4));
                if (cardEntryPrev_ != nullptr)
                    cardEntryPrev_(rdram, ctx, runtime);
            }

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
                cardEntryPrev_ = prev;
                runtime.replaceFunction(kCardEntryPc, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    instance().onCardEntry(rdram, ctx, rt);
                });
                std::fprintf(stderr, "[cardinit] card entry wrapper installed (TOL_CARD_INIT_FIX)\n");
            }

            // ---- CARD SPRITE SOURCE PROBE (TOL_TRACE_CARDSPR=1) ---------------------------------
            // The startup panel is drawn by the sprite quad routine FUN_00239D00 (sprite vtable
            // [0x3D4CA0]+0x14), which builds its GS primitive from the sprite object:
            //   +0x14/+0x16  top-left x/y (16-bit)
            //   +0x18/+0x1A  width/height (16-bit)
            //   +0x1C..+0x1F RGBA (8-bit each)
            //   +0x20        texture object pointer (-> TEX0 upload)
            //   +0x24..+0x30 UV coordinates
            // The card node points at the entity at +0x20 and the sprite at +0x24.
            void onCardSpriteDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                static const bool sEnv = tol::env::present("TOL_TRACE_CARDSPR");
                if (sEnv && cardSpriteLogs_ < kMaxProbeLogs)
                    logCardSpriteIfNode(rdram, ctx, runtime);
                if (cardSpritePrev_ != nullptr)
                    cardSpritePrev_(rdram, ctx, runtime);
            }

            void logCardSpriteIfNode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                // a0 = sprite object pointer. Only log draws of the boot-card node's own sprite.
                const uint32_t sprite = GPR_U32(ctx, 4);
                const uint32_t nodeSprite = runtime->Load32(rdram, ctx, kCardNode + kCardSpriteOffset);
                if (sprite != nodeSprite)
                    return;
                ++cardSpriteLogs_;
                const uint32_t entity = runtime->Load32(rdram, ctx, kCardNode + kCardEntityOffset);
                // $gp-0x7A04 (i.e. [$gp + 0xFFFF85FC]) holds the GFX context pointer; it lives in
                // the scratchpad (0x70000000..0x70003FFF), with loader/xform pointers at +0x1248/+0x124C.
                const uint32_t gfxCtx = runtime->Load32(rdram, ctx, GPR_U32(ctx, 28) + 0xFFFF85FCu);
                const bool gfxInScratchpad = gfxCtx >= 0x70000000u && gfxCtx < 0x70004000u;
                const uint32_t loader = gfxInScratchpad ? runtime->Load32(rdram, ctx, gfxCtx + 0x1248u) : 0u;
                const uint32_t transform = gfxInScratchpad ? runtime->Load32(rdram, ctx, gfxCtx + 0x124Cu) : 0u;
                // VU0 data memory: q0 at +0x00, q3 at +0x30, q7 at +0x70, q8 at +0x80.
                uint32_t q0[4] = {}, q3[4] = {}, q7[4] = {}, q8[4] = {};
                if (const uint8_t *vu0 = runtime->memory().getVU0Data())
                {
                    std::memcpy(q0, vu0 + 0x00u, 16u);
                    std::memcpy(q3, vu0 + 0x30u, 16u);
                    std::memcpy(q7, vu0 + 0x70u, 16u);
                    std::memcpy(q8, vu0 + 0x80u, 16u);
                }
                std::fprintf(stderr,
                             "[cardspr] #%u spr=0x%08X xywh=%d,%d,%d,%d rgba=%u,%u,%u,%u tex=0x%08X "
                             "u=%u,%u,%u,%u | ent=0x%08X pos=(%.2f,%.2f,%.2f,%.2f) "
                             "scale=(%.3f,%.3f,%.3f) op=%.3f | gfx=0x%08X loader=0x%08X xform=0x%08X | "
                             "q0=%08X,%08X,%08X,%08X q3=%08X,%08X,%08X,%08X q7=%08X,%08X,%08X,%08X "
                             "q8=%08X,%08X,%08X,%08X\n",
                             cardSpriteLogs_, sprite,
                             static_cast<int32_t>(runtime->Load16(rdram, ctx, sprite + 0x14u)),
                             static_cast<int32_t>(runtime->Load16(rdram, ctx, sprite + 0x16u)),
                             static_cast<int32_t>(runtime->Load16(rdram, ctx, sprite + 0x18u)),
                             static_cast<int32_t>(runtime->Load16(rdram, ctx, sprite + 0x1au)),
                             runtime->Load8(rdram, ctx, sprite + 0x1cu), runtime->Load8(rdram, ctx, sprite + 0x1du),
                             runtime->Load8(rdram, ctx, sprite + 0x1eu), runtime->Load8(rdram, ctx, sprite + 0x1fu),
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
                             readGuestFloat(runtime, rdram, ctx, entity + 0x5cu), gfxCtx, loader, transform,
                             q0[0], q0[1], q0[2], q0[3], q3[0], q3[1], q3[2], q3[3],
                             q7[0], q7[1], q7[2], q7[3], q8[0], q8[1], q8[2], q8[3]);
            }

            // Wrapper around FUN_001EC150: logs the boot-card entity state and its VU0 VF8 before
            // delegating to the real entity draw.
            void onCardEntityDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                static const bool sEnv = tol::env::present("TOL_TRACE_CARDSPR");
                if (sEnv && cardEntityDrawLogs_ < kMaxProbeLogs)
                    logCardEntityIfNode(rdram, ctx, runtime);
                if (cardEntityDrawPrev_ != nullptr)
                    cardEntityDrawPrev_(rdram, ctx, runtime);
            }

            void logCardEntityIfNode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint32_t entity = GPR_U32(ctx, 4);
                const uint32_t nodeEntity = runtime->Load32(rdram, ctx, kCardNode + kCardEntityOffset);
                if (entity != nodeEntity)
                    return;
                ++cardEntityDrawLogs_;
                alignas(16) float vf8[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                std::memcpy(vf8, &ctx->vu0_vf[8], 16u);
                std::fprintf(stderr,
                             "[cardent] #%u ent=0x%08X pos=(%.2f,%.2f,%.2f,%.2f) "
                             "scale=(%.3f,%.3f,%.3f) op=%.3f flags=0x%04X | "
                             "vf8=(%.3f,%.3f,%.3f,%.3f) sprite=0x%08X\n",
                             cardEntityDrawLogs_, entity,
                             readGuestFloat(runtime, rdram, ctx, entity + 0x40u),
                             readGuestFloat(runtime, rdram, ctx, entity + 0x44u),
                             readGuestFloat(runtime, rdram, ctx, entity + 0x48u),
                             readGuestFloat(runtime, rdram, ctx, entity + 0x4cu),
                             readGuestFloat(runtime, rdram, ctx, entity + 0x50u),
                             readGuestFloat(runtime, rdram, ctx, entity + 0x54u),
                             readGuestFloat(runtime, rdram, ctx, entity + 0x58u),
                             readGuestFloat(runtime, rdram, ctx, entity + 0x5cu),
                             runtime->Load16(rdram, ctx, entity + 0x6eu), vf8[0], vf8[1], vf8[2], vf8[3],
                             runtime->Load32(rdram, ctx, entity + 0x68u));
                // Periodically print the entity's 4x4 matrix (+0x10..+0x4F) next to the card node's
                // first 0x40 bytes so transforms can be compared against the reference dump.
                if (cardEntityDrawLogs_ > 4u && (cardEntityDrawLogs_ % 10u) != 0u)
                    return;
                std::fprintf(stderr, "[cardmtx] #%u", cardEntityDrawLogs_);
                for (uint32_t offset = 0x10u; offset < 0x50u; offset += 4u)
                    std::fprintf(stderr, " %g", readGuestFloat(runtime, rdram, ctx, entity + offset));
                std::fprintf(stderr, " | node:");
                for (uint32_t offset = 0x00u; offset < 0x40u; offset += 4u)
                    std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, kCardNode + offset));
                std::fprintf(stderr, "\n");
            }

            // Installs the optional card draw diagnostics (TOL_TRACE_CARDSPR=1).
            void installCardDrawProbes(PS2Runtime &runtime)
            {
                if (!tol::env::present("TOL_TRACE_CARDSPR"))
                    return;
                if (PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(kCardSpriteBuilderPc))
                {
                    cardSpritePrev_ = prev;
                    runtime.replaceFunction(kCardSpriteBuilderPc,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().onCardSpriteDraw(rdram, ctx, rt);
                                            });
                    std::fprintf(stderr, "[cardspr] probe installed on 0x%08X (sprite)\n", kCardSpriteBuilderPc);
                }
                if (PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(kCardEntityDrawPc))
                {
                    cardEntityDrawPrev_ = prev;
                    runtime.replaceFunction(kCardEntityDrawPc,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().onCardEntityDraw(rdram, ctx, rt);
                                            });
                    std::fprintf(stderr, "[cardspr] probe installed on 0x%08X (entity)\n", kCardEntityDrawPc);
                }
            }
        };
    } // namespace

    void install(PS2Runtime &runtime)
    {
        BootLogosFeature::instance().install(runtime);
    }
} // namespace tol::features::bootLogos
