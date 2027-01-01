#include "gfx/gs/gs_vram.h"

#include "runtime/gs/gs_types.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "runtime/gs/ps2_gs_psmt4.h"

#include <algorithm>
#include <cstring>
#include <mutex>

namespace tol::gfx {

namespace {

// GSMem's swizzle tables are computed once at runtime, not constant-initialised.
void ensureLookupTables() {
    static std::once_flag once;
    std::call_once(once, [] { GSMem::InitLookupTables(); });
}

// Swizzle offsets inside an 8 KiB page, relative to block 0. The reader adds
// the base block offset, matching GSMem's PageTable. Values are pixel indices
// within the page (CT32: 64x32 pixels) or byte indices (P8: 128x64 bytes).
using RowOffsetTable64 = std::array<std::array<uint16_t, 64>, 32>;
using RowOffsetTable128 = std::array<std::array<uint16_t, 128>, 64>;

constexpr RowOffsetTable64 kC32Rows = [] {
    RowOffsetTable64 table{};
    for (uint32_t y = 0u; y < 32u; ++y) {
        for (uint32_t x = 0u; x < 64u; ++x) {
            const uint32_t blockId = GSPSMCT32::blockTable32[(y >> 3u) & 3u][(x >> 3u) & 7u];
            const uint32_t column = GSPSMCT32::columnTable32[y & 7u][x & 7u];
            table[y][x] = static_cast<uint16_t>(blockId * 64u + column);
        }
    }
    return table;
}();

constexpr RowOffsetTable128 kP8Rows = [] {
    RowOffsetTable128 table{};
    for (uint32_t y = 0u; y < 64u; ++y) {
        for (uint32_t x = 0u; x < 128u; ++x) {
            const uint32_t blockId = GSPSMT8::blockTable8[(y >> 4u) & 3u][(x >> 4u) & 7u];
            const uint32_t column = GSPSMT8::columnTable8[y & 15u][x & 15u];
            table[y][x] = static_cast<uint16_t>(blockId * 256u + column);
        }
    }
    return table;
}();

// PSMT4 page offsets: byte offset within the block-0 layout (0..8191) plus
// bit 13 for the high nibble. 128x128 nibbles per page, 32 KiB table.
using RowOffsetTableP4 = std::array<std::array<uint16_t, 128>, 128>;
const RowOffsetTableP4 kP4Rows = [] {
    RowOffsetTableP4 table{};
    for (uint32_t y = 0u; y < 128u; ++y) {
        for (uint32_t x = 0u; x < 128u; ++x) {
            const uint32_t blockId = GSPSMT4::blockTable4[(y >> 4u) & 7u][(x >> 5u) & 3u];
            const uint32_t column = GSPSMT4::columnTable4[y & 15u][x & 31u];
            const uint32_t nibble = blockId * 512u + column;
            table[y][x] = static_cast<uint16_t>((nibble >> 1u) | ((nibble & 1u) << 13u));
        }
    }
    return table;
}();

} // namespace

void gsReadRowCT32(const uint8_t *vram, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y,
                   uint32_t count, uint8_t *dst) {
    if (count == 0u)
        return;
    constexpr uint32_t kPixelsMask = (kGsVramBytes / 4u) - 1u;
    const uint32_t block = bp & 31u;
    const uint32_t basePage = bp >> 5u;
    const uint32_t pagesPerRow = bw; // (bw * 64) / 64
    const uint32_t blockBase = block * 64u;
    const auto &row = kC32Rows[y & 31u];
    uint32_t page = basePage + (y >> 5u) * pagesPerRow + (x >> 6u);
    uint32_t xInPage = x & 63u;
    while (count > 0u) {
        const uint32_t segment = count < (64u - xInPage) ? count : (64u - xInPage);
        const uint32_t pageBase = (page * 2048u) & kPixelsMask;
        if (pageBase + 4096u <= kPixelsMask + 1u) {
            const uint8_t *base = vram + (pageBase + blockBase) * 4u;
            // Even/odd x pairs are adjacent words in the CT32 swizzle and in
            // the output row, so half the loop does one 8-byte copy.
            uint32_t i = 0u;
            uint32_t xi = xInPage;
            if ((xi & 1u) != 0u && segment != 0u) {
                uint32_t value;
                std::memcpy(&value, base + row[xi] * 4u, 4u);
                std::memcpy(dst, &value, 4u);
                dst += 4;
                i = 1u;
                xi += 1u;
            }
            for (; i + 1u < segment; i += 2u, xi += 2u) {
                uint64_t pair;
                std::memcpy(&pair, base + row[xi] * 4u, 8u);
                std::memcpy(dst, &pair, 8u);
                dst += 8;
            }
            if (i < segment) {
                uint32_t value;
                std::memcpy(&value, base + row[xi] * 4u, 4u);
                std::memcpy(dst, &value, 4u);
                dst += 4;
            }
        } else {
            for (uint32_t i = 0u; i < segment; ++i) {
                const uint32_t pixel = (pageBase + blockBase + row[xInPage + i]) & kPixelsMask;
                std::memcpy(dst, vram + pixel * 4u, 4u);
                dst += 4;
            }
        }
        xInPage += segment;
        if (xInPage == 64u) {
            xInPage = 0u;
            ++page;
        }
        count -= segment;
    }
}

void gsReadRowP8(const uint8_t *vram, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y,
                 uint32_t count, uint8_t *dst) {
    if (count == 0u)
        return;
    constexpr uint32_t kBytesMask = kGsVramBytes - 1u;
    const uint32_t block = bp & 31u;
    const uint32_t basePage = bp >> 5u;
    // A 64-pixel buffer (TBW=1) still addresses 128-pixel-wide PSMT8 pages
    // one page row at a time, matching GSPSMT8::addrPSMT8 and the GPU index
    // expansion shader. A zero stride folded every row onto page 0.
    const uint32_t pagesPerRow = std::max<uint32_t>((bw * 64u) / 128u, 1u);
    const uint32_t blockBase = block * 256u;
    const auto &row = kP8Rows[y & 63u];
    uint32_t page = basePage + (y >> 6u) * pagesPerRow + (x >> 7u);
    uint32_t xInPage = x & 127u;
    while (count > 0u) {
        const uint32_t segment = count < (128u - xInPage) ? count : (128u - xInPage);
        const uint32_t pageBase = (page * 8192u) & kBytesMask;
        if (pageBase + 16384u <= kBytesMask + 1u) {
            const uint8_t *base = vram + pageBase + blockBase;
            for (uint32_t i = 0u; i < segment; ++i)
                dst[i] = base[row[xInPage + i]];
        } else {
            for (uint32_t i = 0u; i < segment; ++i)
                dst[i] = vram[(pageBase + blockBase + row[xInPage + i]) & kBytesMask];
        }
        dst += segment;
        xInPage += segment;
        if (xInPage == 128u) {
            xInPage = 0u;
            ++page;
        }
        count -= segment;
    }
}

void gsReadRowP4(const uint8_t *vram, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y,
                 uint32_t count, uint8_t *dst) {
    if (count == 0u)
        return;
    constexpr uint32_t kByteMask = kGsVramBytes - 1u;
    constexpr uint32_t kNibbleMask = kGsVramBytes * 2u - 1u;
    const uint32_t block = bp & 31u;
    const uint32_t basePage = bp >> 5u;
    const uint32_t pagesPerRow = std::max<uint32_t>((bw * 64u) / 128u, 1u);
    const uint32_t blockNibbles = block * 512u;
    const auto &row = kP4Rows[y & 127u];
    uint32_t page = basePage + (y >> 7u) * pagesPerRow + (x >> 7u);
    uint32_t xInPage = x & 127u;
    while (count > 0u) {
        const uint32_t segment = count < (128u - xInPage) ? count : (128u - xInPage);
        const uint32_t pageNibble = (page * 16384u) & kNibbleMask;
        const uint32_t baseByte = ((pageNibble + blockNibbles) >> 1u) & kByteMask;
        if (baseByte + 8192u <= kByteMask + 1u) {
            const uint8_t *base = vram + baseByte;
            for (uint32_t i = 0u; i < segment; ++i) {
                const uint16_t e = row[xInPage + i];
                dst[i] = static_cast<uint8_t>((base[e & 0x1FFFu] >> ((e >> 13u) * 4u)) & 0x0Fu);
            }
        } else {
            const uint32_t origin = (page * 16384u + blockNibbles) & kNibbleMask;
            for (uint32_t i = 0u; i < segment; ++i) {
                const uint16_t e = row[xInPage + i];
                const uint32_t nibble = (origin + ((e & 0x1FFFu) << 1u) + (e >> 13u)) & kNibbleMask;
                dst[i] = static_cast<uint8_t>((vram[nibble >> 1u] >> ((nibble & 1u) * 4u)) & 0x0Fu);
            }
        }
        dst += segment;
        xInPage += segment;
        if (xInPage == 128u) {
            xInPage = 0u;
            ++page;
        }
        count -= segment;
    }
}

GsPageExtent gsPageExtent(uint32_t psm) {
    switch (psm & 0x3fu) {
    case GS_PSM_CT32:
    case GS_PSM_CT24:
    case GS_PSM_Z32:
    case GS_PSM_Z24:
    case GS_PSM_T8H:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
        return {64u, 32u};
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        return {64u, 64u};
    case GS_PSM_T8:
        return {128u, 64u};
    case GS_PSM_T4:
        return {128u, 128u};
    default:
        return {};
    }
}

bool gsIsIndexedPsm(uint32_t psm) {
    switch (psm & 0x3fu) {
    case GS_PSM_T8:
    case GS_PSM_T4:
    case GS_PSM_T8H:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
        return true;
    default:
        return false;
    }
}

bool gsIsDepthPsm(uint32_t psm) {
    switch (psm & 0x3fu) {
    case GS_PSM_Z32:
    case GS_PSM_Z24:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        return true;
    default:
        return false;
    }
}

bool gsIsColorFramePsm(uint32_t psm) {
    switch (psm & 0x3fu) {
    case GS_PSM_CT32:
    case GS_PSM_CT24:
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
        return true;
    default:
        return false;
    }
}

uint32_t gsBitsPerPixel(uint32_t psm) {
    return static_cast<uint32_t>(
        GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(psm & 0x3fu)));
}

void gsMarkPages(GsPageSet &pages,
                 uint32_t baseBlock,
                 uint32_t bufferWidth,
                 uint32_t psm,
                 uint32_t width,
                 uint32_t height,
                 uint32_t x,
                 uint32_t y) {
    if (width == 0u || height == 0u)
        return;
    const GsPageExtent extent = gsPageExtent(psm);
    if (!extent.valid()) {
        pages.set();
        return;
    }
    const uint32_t pixelsPerRow = std::max<uint32_t>(bufferWidth, 1u) * 64u;
    const uint32_t pagesPerRow = std::max<uint32_t>(pixelsPerRow / extent.width, 1u);
    const uint32_t lastColumn = (x + width - 1u) / extent.width;
    const uint32_t lastRow = (y + height - 1u) / extent.height;
    const uint32_t basePage = baseBlock >> 5u;

    // A block base inside a page pushes the tail of the rectangle into the
    // next one only when the swizzled block offset overflows the page's 32
    // blocks. CT32's block table bounds that exactly; other formats keep the
    // conservative extra page.
    bool pageOverflow = (baseBlock & 31u) != 0u;
    if (pageOverflow && (psm & 0x3fu) == GS_PSM_CT32) {
        const uint32_t bx0 = x >> 3u, bx1 = (x + width - 1u) >> 3u;
        const uint32_t by0 = y >> 3u, by1 = (y + height - 1u) >> 3u;
        uint32_t maxOffset = 0u;
        for (uint32_t by = by0; by <= by1; ++by)
            for (uint32_t bx = bx0; bx <= bx1; ++bx)
                maxOffset = std::max(maxOffset, uint32_t(GSPSMCT32::blockTable32[by & 3u][bx & 7u]));
        pageOverflow = (baseBlock & 31u) + maxOffset >= 32u;
    }

    for (uint32_t row = y / extent.height; row <= lastRow; ++row) {
        for (uint32_t column = x / extent.width; column <= lastColumn; ++column) {
            const uint32_t page = basePage + row * pagesPerRow + column;
            pages.set(page % kGsPageCount);
            if (pageOverflow)
                pages.set((page + 1u) % kGsPageCount);
        }
    }
}

void gsMarkCoveredPages(GsPageSet &pages,
                        uint32_t baseBlock,
                        uint32_t bufferWidth,
                        uint32_t psm,
                        uint32_t width,
                        uint32_t height,
                        uint32_t x,
                        uint32_t y) {
    const GsPageExtent extent = gsPageExtent(psm);
    const uint32_t pixelsPerRow = std::max<uint32_t>(bufferWidth, 1u) * 64u;
    // Only where page cells tile the buffer exactly; anything else covers
    // no page with certainty.
    if (!extent.valid() || width == 0u || height == 0u || (baseBlock & 31u) != 0u ||
        pixelsPerRow % extent.width != 0u || x + width > pixelsPerRow)
        return;
    const uint32_t pagesPerRow = pixelsPerRow / extent.width;
    const uint32_t firstColumn = (x + extent.width - 1u) / extent.width;
    const uint32_t endColumn = (x + width) / extent.width;
    const uint32_t firstRow = (y + extent.height - 1u) / extent.height;
    const uint32_t endRow = (y + height) / extent.height;
    for (uint32_t row = firstRow; row < endRow; ++row)
        for (uint32_t column = firstColumn; column < endColumn; ++column)
            pages.set(((baseBlock >> 5u) + row * pagesPerRow + column) % kGsPageCount);
}

GsVram::GsVram() {
    ensureLookupTables();
}

void GsVram::attach(uint8_t *storage, uint32_t sizeBytes) {
    ensureLookupTables();
    m_data = storage;
    m_size = storage != nullptr ? sizeBytes : 0u;
}

uint32_t GsVram::read(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const {
    if (!attached())
        return 0u;
    // GSMem's accessors take a mutable pointer even to read.
    uint8_t *storage = const_cast<uint8_t *>(m_data);
    using namespace GSMem;
    switch (psm & 0x3fu) {
    case GS_PSM_CT32: return ReadCT32(storage, base, bw, x, y);
    case GS_PSM_CT24: return ReadCT24(storage, base, bw, x, y);
    case GS_PSM_CT16: return ReadCT16(storage, base, bw, x, y);
    case GS_PSM_CT16S: return ReadCT16S(storage, base, bw, x, y);
    case GS_PSM_T8: return ReadP8(storage, base, bw, x, y);
    case GS_PSM_T4: return ReadP4(storage, base, bw, x, y);
    case GS_PSM_T8H: return ReadP8H(storage, base, bw, x, y);
    case GS_PSM_T4HL: return ReadP4HL(storage, base, bw, x, y);
    case GS_PSM_T4HH: return ReadP4HH(storage, base, bw, x, y);
    case GS_PSM_Z32: return ReadZ32(storage, base, bw, x, y);
    case GS_PSM_Z24: return ReadZ24(storage, base, bw, x, y);
    case GS_PSM_Z16: return ReadZ16(storage, base, bw, x, y);
    case GS_PSM_Z16S: return ReadZ16S(storage, base, bw, x, y);
    default: return 0u;
    }
}

void GsVram::write(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) {
    if (!attached())
        return;
    using namespace GSMem;
    switch (psm & 0x3fu) {
    case GS_PSM_CT32: WriteCT32(m_data, base, bw, x, y, value); break;
    case GS_PSM_CT24: WriteCT24(m_data, base, bw, x, y, value); break;
    case GS_PSM_CT16: WriteCT16(m_data, base, bw, x, y, value); break;
    case GS_PSM_CT16S: WriteCT16S(m_data, base, bw, x, y, value); break;
    case GS_PSM_T8: WriteP8(m_data, base, bw, x, y, value); break;
    case GS_PSM_T4: WriteP4(m_data, base, bw, x, y, value); break;
    case GS_PSM_T8H: WriteP8H(m_data, base, bw, x, y, value); break;
    case GS_PSM_T4HL: WriteP4HL(m_data, base, bw, x, y, value); break;
    case GS_PSM_T4HH: WriteP4HH(m_data, base, bw, x, y, value); break;
    case GS_PSM_Z32: WriteZ32(m_data, base, bw, x, y, value); break;
    case GS_PSM_Z24: WriteZ24(m_data, base, bw, x, y, value); break;
    case GS_PSM_Z16: WriteZ16(m_data, base, bw, x, y, value); break;
    case GS_PSM_Z16S: WriteZ16S(m_data, base, bw, x, y, value); break;
    default: break;
    }
}

} // namespace tol::gfx
