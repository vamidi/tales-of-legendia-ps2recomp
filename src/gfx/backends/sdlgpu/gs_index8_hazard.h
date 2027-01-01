// Hazard tracking for merging deferred indexed-from-target sprites.
//
// A 128x64 PSMT8 page and a 64x32 PSMT32 page hold the same 8 KiB, so a
// palette-expanded texture can be re-interpreted from a live CT32 target. The
// game's post-process pass draws dozens of small sprites per page in a grid
// where each sprite's sampled texels avoid the pixels earlier sprites wrote.
// When that holds, the sprites can share one expansion pass and one draw call
// instead of flushing and expanding per tiny sprite.
//
// The page is tracked as a 32x16 grid of 4x4 texels (512 bits). A sprite's
// sampled texels are mapped through the GS wrap mode to a block rectangle;
// its rasterised target pixels are mapped through the CT32 swizzle to the T8
// blocks they overwrite. Both mappings are conservative (may mark extra
// blocks) so a false "safe" answer is impossible.
#pragma once

#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace tol::gfx::index8
{
    inline constexpr uint32_t kHazardWords = 8u;
    inline constexpr uint32_t kBlocksX = 32u;
    inline constexpr uint32_t kBlocksY = 16u;
    inline constexpr uint32_t kPageWidth = 128u;
    inline constexpr uint32_t kPageHeight = 64u;
    inline constexpr uint32_t kTargetPageWidth = 64u;
    inline constexpr uint32_t kTargetPageHeight = 32u;

    using BlockBits = std::array<uint64_t, kHazardWords>;

    struct Hazard
    {
        BlockBits sample{};
        BlockBits write{};
        bool valid = false;
    };

    inline void setBlockRect(BlockBits &bits, int x0, int y0, int x1,
                             int y1)
    {
        x0 = std::max(0, std::min(int(kBlocksX) - 1, x0));
        x1 = std::max(0, std::min(int(kBlocksX), x1));
        y0 = std::max(0, std::min(int(kBlocksY) - 1, y0));
        y1 = std::max(0, std::min(int(kBlocksY), y1));
        for (int y = y0; y < y1; ++y)
        {
            for (int x = x0; x < x1; ++x)
            {
                const uint32_t bit = static_cast<uint32_t>(y) * kBlocksX + static_cast<uint32_t>(x);
                bits[bit >> 6u] |= uint64_t{1} << (bit & 63u);
            }
        }
    }

    inline bool intersects(const BlockBits &a,
                           const BlockBits &b)
    {
        for (uint32_t i = 0u; i < kHazardWords; ++i)
            if ((a[i] & b[i]) != 0u)
                return true;
        return false;
    }

    // Target pixel (x,y) inside a 64x32 CT32 page -> the four 4x4 T8 blocks its
    // bytes land in. Built once from the same swizzle tables the GPU placement
    // texture uses.
    inline const std::array<uint16_t, kTargetPageWidth * kTargetPageHeight * 4u> &
    pixelBlocks()
    {
        static const std::array<uint16_t, kTargetPageWidth * kTargetPageHeight * 4u> table = [] {
            std::array<uint16_t, kTargetPageWidth * kTargetPageHeight * 4u> out{};
            std::array<uint16_t, 2048> wordPixel{};
            for (uint32_t y = 0u; y < kTargetPageHeight; ++y)
                for (uint32_t x = 0u; x < kTargetPageWidth; ++x)
                    wordPixel[GSPSMCT32::addrPSMCT32(0u, 1u, x, y) >> 2u] =
                        static_cast<uint16_t>(x | (y << 8u));
            for (uint32_t y = 0u; y < kPageHeight; ++y)
            {
                for (uint32_t x = 0u; x < kPageWidth; ++x)
                {
                    const uint32_t addr = GSPSMT8::addrPSMT8(0u, 2u, x, y);
                    const uint16_t pixel = wordPixel[addr >> 2u];
                    const uint32_t px = pixel & 0xffu;
                    const uint32_t py = pixel >> 8u;
                    const uint32_t byteIndex = addr & 3u;
                    out[(size_t(py) * kTargetPageWidth + px) * 4u + byteIndex] =
                        static_cast<uint16_t>((y / 4u) * kBlocksX + (x / 4u));
                }
            }
            return out;
        }();
        return table;
    }

    // Everything the hazard mapper needs from one sprite draw. Positions are
    // GS pixels relative to the target origin; UVs are the GS 1/16-texel
    // fixed-point pair (FST=1).
    struct SpriteInput
    {
        uint16_t u0 = 0u, v0 = 0u, u1 = 0u, v1 = 0u;
        float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
        bool linear = false;
        // Inclusive scissor bounds, in the target's local pixels.
        int32_t scissorX0 = 0, scissorY0 = 0, scissorX1 = 0, scissorY1 = 0;
        // CT32 target view (scale 1, 64-pixel page aligned).
        uint32_t targetBasePage = 0u;
        uint32_t targetBufferWidth = 1u;
        uint32_t targetWidth = 0u;
        uint32_t targetHeight = 0u;
        // Source indexed texture: exactly one 128x64 page at texturePage. The
        // CT32 view that expands it may cover that page at any wrapped cell;
        // only writes landing physically in texturePage can change its bytes.
        uint32_t texturePage = 0u;
        bool sourceCompatible = false;
        // When the sampled view is not the render target itself, cross-surface
        // page aliasing needs the existing flush/import path; do not merge a
        // sprite that writes the sampled page.
        bool rejectSourcePageWrites = false;
        // Decoded CLAMP register.
        uint32_t wrapU = 0u, wrapV = 0u;
        uint32_t regionMinU = 0u, regionMaxU = 0u, regionMinV = 0u, regionMaxV = 0u;
    };

    // Conservative output texel interval for one axis: every integer texel in
    // [loRaw, hiRaw] (expanded for bilinear taps) is transformed by the GS wrap
    // mode and clamped to the texture. REGION_REPEAT is a bit mask, so folding
    // can reach texels far from the input range; enumerating the small span is
    // exact and cheap for these tiles.
    inline bool wrapAxisSpan(float loRaw, float hiRaw, bool linear, uint32_t wrap, uint32_t size,
                             uint32_t regionMin, uint32_t regionMax, int &outLo, int &outHi)
    {
        if (!std::isfinite(loRaw) || !std::isfinite(hiRaw) || size == 0u)
            return false;
        const float bias = linear ? 0.5f : 0.0f;
        const int lo = int(std::floor(loRaw - bias));
        const int hi = int(std::floor(hiRaw - bias)) + (linear ? 1 : 0);
        const int sizeInt = int(size);
        if (hi - lo + 1 > sizeInt * 4 + 8)
        {
            outLo = 0;
            outHi = sizeInt;
            return true;
        }
        const bool powerOfTwo = (size & (size - 1u)) == 0u;
        int mn = sizeInt - 1;
        int mx = 0;
        for (int texel = lo; texel <= hi; ++texel)
        {
            int mapped = texel;
            switch (wrap)
            {
            case 3u: // REGION_REPEAT: (texel & MIN) | MAX
                mapped = (texel & int(regionMin)) | int(regionMax);
                break;
            case 2u: // REGION_CLAMP
                mapped = std::clamp(texel, int(regionMin), int(regionMax));
                break;
            case 0u: // REPEAT
                mapped = powerOfTwo ? (texel & (sizeInt - 1)) : texel;
                break;
            case 1u: // CLAMP
            default:
                break;
            }
            mapped = std::clamp(mapped, 0, sizeInt - 1);
            mn = std::min(mn, mapped);
            mx = std::max(mx, mapped);
        }
        outLo = mn;
        outHi = mx + 1;
        return true;
    }

    inline Hazard computeSpriteHazard(const SpriteInput &in)
    {
        Hazard out;
        if (!in.sourceCompatible || in.targetWidth != in.targetBufferWidth * 64u ||
            (in.targetWidth & 63u) != 0u || in.targetHeight == 0u)
            return out;
        int u0 = 0, u1 = 0, v0 = 0, v1 = 0;
        if (!wrapAxisSpan(std::min(float(in.u0), float(in.u1)) / 16.0f,
                          std::max(float(in.u0), float(in.u1)) / 16.0f, in.linear, in.wrapU,
                          kPageWidth, in.regionMinU, in.regionMaxU, u0, u1))
            return out;
        if (!wrapAxisSpan(std::min(float(in.v0), float(in.v1)) / 16.0f,
                          std::max(float(in.v0), float(in.v1)) / 16.0f, in.linear, in.wrapV,
                          kPageHeight, in.regionMinV, in.regionMaxV, v0, v1))
            return out;
        setBlockRect(out.sample, u0 / 4, v0 / 4, (u1 + 3) / 4, (v1 + 3) / 4);

        if (!std::isfinite(in.x0) || !std::isfinite(in.x1) || !std::isfinite(in.y0) ||
            !std::isfinite(in.y1))
            return out;
        int wx0 = std::max(0, int(std::floor(std::min(in.x0, in.x1))));
        int wy0 = std::max(0, int(std::floor(std::min(in.y0, in.y1))));
        int wx1 = std::min(int(in.targetWidth), int(std::ceil(std::max(in.x0, in.x1))));
        int wy1 = std::min(int(in.targetHeight), int(std::ceil(std::max(in.y0, in.y1))));
        wx0 = std::max(wx0, int(in.scissorX0));
        wy0 = std::max(wy0, int(in.scissorY0));
        wx1 = std::min(wx1, int(in.scissorX1) + 1);
        wy1 = std::min(wy1, int(in.scissorY1) + 1);
        if (wx0 < wx1 && wy0 < wy1)
        {
            const auto &table = pixelBlocks();
            for (uint32_t row = uint32_t(wy0) >> 5u; row <= (uint32_t(wy1 - 1) >> 5u); ++row)
            {
                for (uint32_t column = uint32_t(wx0) >> 6u;
                     column <= (uint32_t(wx1 - 1) >> 6u); ++column)
                {
                    const uint32_t page =
                        (in.targetBasePage + row * in.targetBufferWidth + column) % 512u;
                    if (page != in.texturePage)
                        continue;
                    const int xBegin = std::max(wx0, int(column * 64u));
                    const int xEnd = std::min(wx1, int(column * 64u + 64u));
                    const int yBegin = std::max(wy0, int(row * 32u));
                    const int yEnd = std::min(wy1, int(row * 32u + 32u));
                    for (int y = yBegin; y < yEnd; ++y)
                    {
                        for (int x = xBegin; x < xEnd; ++x)
                        {
                            const uint16_t *blocks =
                                &table[(size_t(y & 31) * kTargetPageWidth +
                                        size_t(x & 63)) * 4u];
                            for (uint32_t i = 0u; i < 4u; ++i)
                            {
                                const uint32_t bit = blocks[i];
                                out.write[bit >> 6u] |= uint64_t{1} << (bit & 63u);
                            }
                        }
                    }
                }
            }
        }
        if (in.rejectSourcePageWrites)
        {
            for (uint64_t word : out.write)
                if (word != 0u)
                    return out;
        }
        out.valid = true;
        return out;
    }
} // namespace tol::gfx::index8
