// Bit-exact pixel coverage mask for one render surface, in GS pixels.
//
// Destination-alpha-test (DATE) draws that share a snapshot of the colour
// target must not write any pixel an earlier draw in the same snapshot wrote:
// the later draw's test would otherwise read stale destination alpha rather
// than what the earlier draw produced. The draws are scattered small sprites
// whose bounding-box union covers the screen almost at once, so a union
// rectangle rejects nearly every merge; this mask keeps exact coverage instead
// and is deliberately independent of the backend's batch structs.
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace tol::gfx
{
class GsPixelMask
{
public:
    // Sizes the mask to a surface. No-op when the size is unchanged, so a
    // caller can call it on every new batch without reallocating.
    void configure(uint32_t width,
                   uint32_t height)
    {
        if (width == m_width && height == m_height)
            return;
        m_width = width;
        m_height = height;
        m_stride = (width + 63u) >> 6u;
        m_words.assign(static_cast<size_t>(m_stride) * height, 0u);
    }

    void reset()
    {
        std::fill(m_words.begin(), m_words.end(), 0u);
    }

    // Tests whether any pixel in the half-open rectangle is already marked.
    bool intersects(uint32_t x0,
                    uint32_t y0,
                    uint32_t x1,
                    uint32_t y1) const
    {
        if (!clip(x0, y0, x1, y1))
            return false;
        const uint32_t firstWord = x0 >> 6u;
        const uint32_t lastWord = (x1 - 1u) >> 6u;
        const uint64_t firstMask = ~uint64_t{0} << (x0 & 63u);
        const uint64_t lastMask = ~uint64_t{0} >> (63u - ((x1 - 1u) & 63u));
        for (uint32_t y = y0; y < y1; ++y)
        {
            const uint64_t *row = &m_words[static_cast<size_t>(y) * m_stride];
            if (firstWord == lastWord)
            {
                if ((row[firstWord] & firstMask & lastMask) != 0u)
                    return true;
                continue;
            }
            if ((row[firstWord] & firstMask) != 0u)
                return true;
            for (uint32_t word = firstWord + 1u; word < lastWord; ++word)
                if (row[word] != 0u)
                    return true;
            if ((row[lastWord] & lastMask) != 0u)
                return true;
        }
        return false;
    }

    // Marks every pixel in the half-open rectangle.
    void mark(uint32_t x0,
              uint32_t y0,
              uint32_t x1,
              uint32_t y1)
    {
        if (!clip(x0, y0, x1, y1))
            return;
        const uint32_t firstWord = x0 >> 6u;
        const uint32_t lastWord = (x1 - 1u) >> 6u;
        const uint64_t firstMask = ~uint64_t{0} << (x0 & 63u);
        const uint64_t lastMask = ~uint64_t{0} >> (63u - ((x1 - 1u) & 63u));
        for (uint32_t y = y0; y < y1; ++y)
        {
            uint64_t *row = &m_words[static_cast<size_t>(y) * m_stride];
            if (firstWord == lastWord)
            {
                row[firstWord] |= firstMask & lastMask;
                continue;
            }
            row[firstWord] |= firstMask;
            for (uint32_t word = firstWord + 1u; word < lastWord; ++word)
                row[word] = ~uint64_t{0};
            row[lastWord] |= lastMask;
        }
    }

private:
    bool clip(uint32_t &x0,
              uint32_t &y0,
              uint32_t &x1,
              uint32_t &y1) const
    {
        if (m_width == 0u || m_height == 0u)
            return false;
        x0 = std::min(x0, m_width);
        x1 = std::min(x1, m_width);
        y0 = std::min(y0, m_height);
        y1 = std::min(y1, m_height);
        return x0 < x1 && y0 < y1;
    }

    uint32_t m_width = 0u;
    uint32_t m_height = 0u;
    uint32_t m_stride = 0u;
    std::vector<uint64_t> m_words;
};
} // namespace tol::gfx
