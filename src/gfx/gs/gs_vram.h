// GS local memory: typed pixel access and page-range tracking.
//
// The 4 MiB the GS calls local memory stays the backing store for every
// backend. A hardware backend caches parts of it as GPU textures, but the bytes
// here remain the definition of what those caches hold, so cache lookup,
// invalidation and resolve all speak in terms of this file's page sets.
//
// Nothing here knows about SDL or any graphics API.
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace tol::gfx {

// 4 MiB in 8 KiB pages. A page is the GS's own allocation granularity and the
// finest unit at which two resources can be said not to overlap.
inline constexpr uint32_t kGsVramBytes = 4u * 1024u * 1024u;
inline constexpr uint32_t kGsPageBytes = 8192u;
inline constexpr uint32_t kGsPageCount = kGsVramBytes / kGsPageBytes;

// Fixed 512-bit page set. Exposes word-level iteration so page-to-rectangle
// mapping costs O(set pages) instead of walking every cell of a surface.
class GsPageSet
{
public:
    using Word = uint64_t;
    static constexpr size_t kWordCount = (kGsPageCount + 63u) / 64u;

    constexpr GsPageSet() = default;
    constexpr GsPageSet(uint64_t low)
    {
        m_words[0] = low;
        maskTail();
    }

    GsPageSet &set()
    {
        m_words.fill(~Word{0});
        maskTail();
        return *this;
    }
    GsPageSet &reset()
    {
        m_words.fill(0u);
        return *this;
    }
    GsPageSet &set(size_t index, bool value = true)
    {
        if (index >= kGsPageCount)
            return *this;
        Word &word = m_words[index >> 6u];
        const Word bit = Word{1} << (index & 63u);
        word = value ? (word | bit) : (word & ~bit);
        return *this;
    }
    GsPageSet &reset(size_t index) { return set(index, false); }

    bool test(size_t index) const
    {
        if (index >= kGsPageCount)
            return false;
        return ((m_words[index >> 6u] >> (index & 63u)) & Word{1}) != 0u;
    }
    bool operator[](size_t index) const { return test(index); }

    bool any() const
    {
        for (Word word : m_words)
            if (word != 0u)
                return true;
        return false;
    }
    bool intersects(const GsPageSet &other) const
    {
        for (size_t i = 0u; i < kWordCount; ++i)
            if ((m_words[i] & other.m_words[i]) != 0u)
                return true;
        return false;
    }
    bool none() const { return !any(); }
    size_t count() const
    {
        size_t total = 0u;
        for (Word word : m_words)
            total += static_cast<size_t>(std::popcount(word));
        return total;
    }
    static constexpr size_t size() { return kGsPageCount; }

    GsPageSet &operator|=(const GsPageSet &other)
    {
        for (size_t i = 0u; i < kWordCount; ++i)
            m_words[i] |= other.m_words[i];
        return *this;
    }
    GsPageSet &operator&=(const GsPageSet &other)
    {
        for (size_t i = 0u; i < kWordCount; ++i)
            m_words[i] &= other.m_words[i];
        return *this;
    }
    GsPageSet &operator^=(const GsPageSet &other)
    {
        for (size_t i = 0u; i < kWordCount; ++i)
            m_words[i] ^= other.m_words[i];
        return *this;
    }
    GsPageSet operator~() const
    {
        GsPageSet result;
        for (size_t i = 0u; i < kWordCount; ++i)
            result.m_words[i] = ~m_words[i];
        result.maskTail();
        return result;
    }
    friend GsPageSet operator|(GsPageSet left, const GsPageSet &right) { return left |= right; }
    friend GsPageSet operator&(GsPageSet left, const GsPageSet &right) { return left &= right; }
    friend GsPageSet operator^(GsPageSet left, const GsPageSet &right) { return left ^= right; }
    bool operator==(const GsPageSet &other) const = default;

    template <typename Fn>
    void forEachSet(Fn &&fn) const
    {
        for (size_t wordIndex = 0u; wordIndex < kWordCount; ++wordIndex) {
            Word word = m_words[wordIndex];
            while (word != 0u) {
                const uint32_t bit = static_cast<uint32_t>(std::countr_zero(word));
                fn(static_cast<uint32_t>(wordIndex * 64u + bit));
                word &= word - 1u;
            }
        }
    }

private:
    void maskTail()
    {
        constexpr uint32_t used = kGsPageCount % 64u;
        if (used != 0u)
            m_words[kWordCount - 1u] &= (Word{1} << used) - Word{1};
    }

    std::array<Word, kWordCount> m_words{};
};

// Pixel dimensions of one 8 KiB page in a given PSM. Zero for PSMs with no
// defined page geometry, which callers must treat as "assume everything".
struct GsPageExtent {
    uint32_t width = 0u;
    uint32_t height = 0u;

    bool valid() const { return width != 0u && height != 0u; }
};

// Consecutive-x row reads with the GS swizzle compiled in. Same layout and
// 4 MiB wrap semantics as GSMem::ReadRowCT32/P8, without per-pixel table
// indirection. Used on the backend's per-frame upload and patch paths.
void gsReadRowCT32(const uint8_t *vram, uint32_t baseBlock, uint32_t bufferWidth,
                   uint32_t x, uint32_t y, uint32_t count, uint8_t *dst);
void gsReadRowP8(const uint8_t *vram, uint32_t baseBlock, uint32_t bufferWidth,
                 uint32_t x, uint32_t y, uint32_t count, uint8_t *dst);
void gsReadRowP4(const uint8_t *vram, uint32_t baseBlock, uint32_t bufferWidth,
                 uint32_t x, uint32_t y, uint32_t count, uint8_t *dst);

GsPageExtent gsPageExtent(uint32_t psm);

bool gsIsIndexedPsm(uint32_t psm);
bool gsIsDepthPsm(uint32_t psm);
// True for the PSMs a FRAME register may legally name.
bool gsIsColorFramePsm(uint32_t psm);
uint32_t gsBitsPerPixel(uint32_t psm);

// Marks every page a (base, bufferWidth, psm) rectangle can touch.
//
// Deliberately conservative in two directions: a block base that is not page
// aligned can carry into the next physical page, and an unknown PSM marks
// everything. Over-marking costs a spurious cache invalidation; under-marking
// silently renders stale data.
void gsMarkPages(GsPageSet &pages,
                 uint32_t baseBlock,
                 uint32_t bufferWidth,
                 uint32_t psm,
                 uint32_t width,
                 uint32_t height,
                 uint32_t x = 0u,
                 uint32_t y = 0u);

// The pages a rectangle writes completely, so none of their old contents
// survive it. A subset of gsMarkPages; empty where page cells do not tile the
// buffer exactly.
void gsMarkCoveredPages(GsPageSet &pages,
                        uint32_t baseBlock,
                        uint32_t bufferWidth,
                        uint32_t psm,
                        uint32_t width,
                        uint32_t height,
                        uint32_t x = 0u,
                        uint32_t y = 0u);

// A view over externally owned GS local memory. GS::init() hands the backend
// the frontend's allocation and other code may read it, so backends write
// through to it rather than keeping a private copy that can silently diverge.
class GsVram {
public:
    GsVram();

    void attach(uint8_t *storage, uint32_t sizeBytes);
    bool attached() const { return m_data != nullptr && m_size != 0u; }

    uint8_t *data() { return m_data; }
    const uint8_t *data() const { return m_data; }
    uint32_t size() const { return m_size; }

    uint32_t read(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const;
    void write(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);

private:
    uint8_t *m_data = nullptr;
    uint32_t m_size = 0u;
};

} // namespace tol::gfx
