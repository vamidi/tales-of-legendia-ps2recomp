// Host pad -> game input layer bridge.
// See pad_input_bridge.h for the game input block layout and the reason for wrapping FUN_00152B70.

#include "pad_input_bridge.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_pad_host.h"
#include "runtime/tol_env.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>

namespace tol::features::padInput
{
    namespace
    {
        constexpr uint32_t kGamePadUpdatePc = 0x00152B70u;
        constexpr uint32_t kPortBlockBase = 0x004969C0u;
        constexpr uint32_t kPortBlockStride = 0x1C0u;
        constexpr uint32_t kPortBlockCount = 2u;
        constexpr uint32_t kHostPort = 0u;

        constexpr uint32_t kHeldOffset = 0x108u;
        constexpr uint32_t kPreviousOffset = 0x10Cu;
        constexpr uint32_t kPressedOffset = 0x110u;
        constexpr uint32_t kReleasedOffset = 0x114u;

        // PS2 button encoding shared by the host pad and the game's output word.
        constexpr uint32_t kButtonCircle = 0x2000u;
        constexpr uint32_t kButtonCross = 0x4000u;
        // Logical button bits FUN_00152B70 ORs in when the swapped held word has Cross/Circle.
        constexpr uint32_t kLogicalFromCircle = 0x10000u;
        constexpr uint32_t kLogicalFromCross = 0x20000u;

        class PadInputBridgeFeature
        {
        public:
            static PadInputBridgeFeature &instance()
            {
                static PadInputBridgeFeature feature;
                return feature;
            }

            void install(PS2Runtime &runtime)
            {
                if (!injectEnabled())
                    return;
                PS2Runtime::RecompiledFunction previous = runtime.lookupFunction(kGamePadUpdatePc);
                if (previous == nullptr)
                {
                    std::fprintf(stderr, "[padbridge] 0x%08X missing from the function table\n",
                                 kGamePadUpdatePc);
                    return;
                }
                previousUpdate_ = previous;
                runtime.replaceFunction(kGamePadUpdatePc,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                            instance().onGamePadUpdate(rdram, ctx, rt);
                                        });
                std::fprintf(stderr, "[padbridge] host pad bridge installed on 0x%08X\n", kGamePadUpdatePc);
            }

        private:
            struct PortState
            {
                uint32_t previousHeld = 0u;
            };

            PS2Runtime::RecompiledFunction previousUpdate_ = nullptr;
            std::array<PortState, kPortBlockCount> ports_;

            static bool injectEnabled()
            {
                static const bool enabled = [] {
                    const std::string value = tol::env::str("TOL_PAD_INJECT");
                    if (value.empty())
                        return true;
                    return !(value[0] == '0' || value[0] == 'n' || value[0] == 'N' || value[0] == 'f' ||
                             value[0] == 'F');
                }();
                return enabled;
            }

            // FUN_00152B70 swaps the Cross/Circle bits when it stores the held word, then derives the
            // logical confirm/cancel bits from the swapped word. Mirror that mapping so the game's
            // menu sees the same encoding the real pad path produces.
            static uint32_t mapHostButtons(uint32_t hostHeld)
            {
                uint32_t held = hostHeld & 0xFFFFu;
                const bool physicalCross = (held & kButtonCross) != 0u;
                const bool physicalCircle = (held & kButtonCircle) != 0u;
                held &= ~(kButtonCross | kButtonCircle);
                if (physicalCross)
                    held |= kButtonCircle;
                if (physicalCircle)
                    held |= kButtonCross;
                if ((held & kButtonCross) != 0u)
                    held |= kLogicalFromCross;
                if ((held & kButtonCircle) != 0u)
                    held |= kLogicalFromCircle;
                return held;
            }

            void onGamePadUpdate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                if (previousUpdate_ != nullptr)
                    previousUpdate_(rdram, ctx, runtime);
                applyHostPort(runtime, rdram, ctx, kHostPort);
            }

            void applyHostPort(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t port)
            {
                if (port >= kPortBlockCount)
                    return;
                const uint32_t held = mapHostButtons(ps2PadHeldMask());
                const uint32_t previous = ports_[port].previousHeld;
                const uint32_t pressed = held & ~previous;
                const uint32_t released = ~held & previous;
                const uint32_t base = kPortBlockBase + port * kPortBlockStride;
                runtime->Store32(rdram, ctx, base + kHeldOffset, held);
                runtime->Store32(rdram, ctx, base + kPreviousOffset, held);
                runtime->Store32(rdram, ctx, base + kPressedOffset, pressed);
                runtime->Store32(rdram, ctx, base + kReleasedOffset, released);
                ports_[port].previousHeld = held;
            }
        };
    } // namespace

    void install(PS2Runtime &runtime)
    {
        PadInputBridgeFeature::instance().install(runtime);
    }
} // namespace tol::features::padInput
