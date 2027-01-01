#include "gfx/backends/sdlgpu/sdlgpu_textures.h"
#include "runtime/tol_env.h"

#include "gfx/backends/sdlgpu/gs_page_watch.h"
#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/backends/sdlgpu/sdlgpu_targets.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/gs/ps2_gs_psmct32.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace tol::gfx {

namespace {
bool traceTexUpd() {
    static const bool on = tol::env::present("TOL_TRACE_TEXUPD");
    return on;
}

// Beyond this the cache is cleared wholesale rather than evicting cleverly.
// A GS scene addresses far fewer distinct textures than this; the cap exists
// so a pathological stream cannot exhaust GPU memory.
constexpr size_t kMaxEntries = 2048u;

uint32_t rgba5551To8888(uint32_t value) {
    const uint32_t r = (value & 0x1fu) << 3u;
    const uint32_t g = ((value >> 5u) & 0x1fu) << 3u;
    const uint32_t b = ((value >> 10u) & 0x1fu) << 3u;
    const uint32_t a = ((value >> 15u) & 0x01u) << 7u;
    return r | (g << 8u) | (b << 16u) | (a << 24u);
}

struct TexaState {
    uint8_t ta0 = 0u;
    bool aem = false;
    uint8_t ta1 = 0u;
};

TexaState unpackTexa(uint32_t packed) {
    return {static_cast<uint8_t>(packed & 0xffu),
            ((packed >> 8u) & 0x1u) != 0u,
            static_cast<uint8_t>((packed >> 16u) & 0xffu)};
}

// TEXA supplies the alpha a format has no room for: CT24 has none at all, and
// CT16's single bit selects between TA0 and TA1. AEM additionally forces alpha
// to zero when RGB is black, which is how a colour-keyed texture is done.
uint32_t applyTexa(const TexaState &texa, uint32_t psm, uint32_t texel) {
    if ((psm & 0x3fu) == GS_PSM_CT32)
        return texel;

    const bool rgbZero = (texel & 0x00ffffffu) == 0u;
    uint8_t alpha = static_cast<uint8_t>((texel >> 24u) & 0xffu);
    switch (psm & 0x3fu) {
    case GS_PSM_CT24:
        alpha = (texa.aem && rgbZero) ? 0u : texa.ta0;
        break;
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
        if ((alpha & 0x80u) != 0u)
            alpha = texa.ta1;
        else
            alpha = (texa.aem && rgbZero) ? 0u : texa.ta0;
        break;
    default:
        break;
    }
    return (texel & 0x00ffffffu) | (static_cast<uint32_t>(alpha) << 24u);
}

// CSM1 swaps address bits 3 and 4 of the palette index; a 16-bit CLUT exposes
// a ninth bit through CSA[4].
uint32_t swizzleClutIndexCsm1(uint32_t index) {
    return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
}

uint32_t resolveClutIndex(uint32_t index, uint32_t cpsm, uint32_t csm, uint32_t csa,
                          uint32_t sourcePsm) {
    const bool fourBitSource = (sourcePsm & 0x3fu) == GS_PSM_T4 ||
                               (sourcePsm & 0x3fu) == GS_PSM_T4HH ||
                               (sourcePsm & 0x3fu) == GS_PSM_T4HL;
    // CSM2 addresses the palette directly through TEXCLUT, and CSA must be
    // zero there, so it does not offset anything.
    if (csm != 0u)
        return fourBitSource ? (index & 0x0fu) : index;

    const bool sixteenBitClut = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
    const uint32_t csaMask = sixteenBitClut ? 0x1fu : 0x0fu;
    const uint32_t indexMask = sixteenBitClut ? 0x1ffu : 0x0ffu;
    const uint32_t base = (csa & csaMask) << 4u;

    uint32_t resolved = index;
    switch (sourcePsm & 0x3fu) {
    case GS_PSM_T4:
    case GS_PSM_T4HH:
    case GS_PSM_T4HL:
        resolved = base + (index & 0x0fu);
        break;
    case GS_PSM_T8:
    case GS_PSM_T8H:
        resolved = base + index;
        break;
    default:
        return index;
    }
    return swizzleClutIndexCsm1(resolved & indexMask);
}

// Writes an expanded texture as a PPM next to a one-line description, when
// TOL_GFX_DUMP_TEXTURES names a directory. Expansion is where PSM, CLUT and
// TEXA all meet, so "is the texture wrong or is the shader wrong" is the first
// question every texturing bug asks.
void dumpTexture(const GsTextureKey &key,
                 const GsTextureIdentity &identity,
                 const std::vector<uint8_t> &rgba,
                 uint64_t index) {
    const char *directory = tol::env::cstr("TOL_GFX_DUMP_TEXTURES");
    if (!directory || *directory == '\0')
        return;

    // Named by identity, not by address: that is the name a replacement pack
    // would use, so a dump doubles as the pack's index.
    char path[512];
    std::snprintf(path, sizeof(path), "%s/%016llx_%016llx_%ux%u_psm%02x.ppm", directory,
                  static_cast<unsigned long long>(identity.texels),
                  static_cast<unsigned long long>(identity.clut), key.width, key.height,
                  key.psm);
    std::FILE *file = std::fopen(path, "wb");
    if (!file)
        return;
    std::fprintf(file, "P6\n%u %u\n255\n", key.width, key.height);
    for (size_t i = 0u; i + 3u < rgba.size(); i += 4u)
        std::fwrite(rgba.data() + i, 1u, 3u, file);
    std::fclose(file);

    uint64_t opaque = 0u;
    uint64_t nonBlack = 0u;
    for (size_t i = 0u; i + 3u < rgba.size(); i += 4u) {
        if (rgba[i] != 0u || rgba[i + 1u] != 0u || rgba[i + 2u] != 0u)
            ++nonBlack;
        if (rgba[i + 3u] != 0u)
            ++opaque;
    }
    std::fprintf(stderr,
                 "[texture %llu] id=%016llx/%016llx tbp0=%04x psm=%02x %ux%u cbp=%04x "
                 "cpsm=%02x csa=%u non-black=%llu alpha>0=%llu\n",
                 static_cast<unsigned long long>(index),
                 static_cast<unsigned long long>(identity.texels),
                 static_cast<unsigned long long>(identity.clut), key.tbp0, key.psm,
                 key.width, key.height, key.cbp, key.cpsm, key.csa,
                 static_cast<unsigned long long>(nonBlack),
                 static_cast<unsigned long long>(opaque));
}

// FNV-1a. Not cryptographic, and does not need to be: a texture pack holds
// thousands of entries, not billions.
constexpr uint64_t kHashSeed = 1469598103934665603ull;

uint64_t hashStep(uint64_t hash, uint64_t value) {
    for (int byte = 0; byte < 8; ++byte) {
        hash ^= (value >> (byte * 8)) & 0xffull;
        hash *= 1099511628211ull;
    }
    return hash;
}

// The same FNV-1a over a byte string, one machine word at a time. The
// per-pixel hashStep it replaces cost eight multiply-xor rounds per texel,
// which at 512x448 was a third of what expansion cost.
uint64_t hashBytes(uint64_t hash, const uint8_t *data, size_t size) {
    size_t i = 0;
    for (; i + 8u <= size; i += 8u) {
        uint64_t word;
        std::memcpy(&word, data + i, sizeof(word));
        hash = (hash ^ word) * 1099511628211ull;
    }
    for (; i < size; ++i)
        hash = (hash ^ data[i]) * 1099511628211ull;
    return hash;
}

} // namespace

size_t GsTextureKeyHash::operator()(const GsTextureKey &key) const {
    uint64_t hash = 1469598103934665603ull;
    auto mix = [&hash](uint64_t value) {
        hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6u) + (hash >> 2u);
    };
    mix(key.tbp0);
    mix(static_cast<uint64_t>(key.tbw) | (static_cast<uint64_t>(key.psm) << 16u) |
        (static_cast<uint64_t>(key.width) << 24u) |
        (static_cast<uint64_t>(key.height) << 40u));
    mix(key.cbp);
    mix(static_cast<uint64_t>(key.cpsm) | (static_cast<uint64_t>(key.csm) << 8u) |
        (static_cast<uint64_t>(key.csa) << 16u));
    mix(key.texa);
    mix(key.texclut);
    return static_cast<size_t>(hash);
}

GsTextureCache::GsTextureCache(SdlGpuDevice &device, GsVram &vram, GsTargetCache &targets)
    : m_device(device), m_vram(vram), m_targets(targets) {}

GsTextureCache::~GsTextureCache() {
    reset();
}

void GsTextureCache::reset() {
    m_pendingUploads.clear();
    if (m_device.valid()) {
        for (auto &[key, entry] : m_entries) {
            (void)key;
            if (entry.texture)
                SDL_ReleaseGPUTexture(m_device.handle(), entry.texture);
            if (entry.indices)
                SDL_ReleaseGPUTexture(m_device.handle(), entry.indices);
            if (entry.paletteTexture)
                SDL_ReleaseGPUTexture(m_device.handle(), entry.paletteTexture);
        }
    }
    m_entries.clear();
    m_deferredEntries.clear();
    for (auto &list : m_texelByPage)
        list.clear();
    for (auto &list : m_clutByPage)
        list.clear();
    for (auto &list : m_deferredTexelByPage)
        list.clear();
    for (auto &list : m_deferredClutByPage)
        list.clear();
    m_pendingExpansions.clear();
    m_pendingIndexExpansions.clear();
    m_lastDeferredValid = false;
    for (auto &slot : m_keyCache)
        slot = {};
    m_paletteUploadCount = 0u;
    releaseUploadPool();
}

void GsTextureCache::noteImageUpload(const GSTransferCommand &command, const uint8_t *data,
                                     uint32_t sizeBytes) {
    if (!data || command.direction != 0u)
        return;
    const uint32_t dpsm = command.bitbltbuf.dpsm & 0x3fu;
    const uint32_t rrw = command.trxreg.rrw;
    const uint32_t rrh = command.trxreg.rrh;
    const uint32_t pixels = rrw * rrh;
    if (pixels != 16u && pixels != 256u)
        return;
    if (command.trxpos.dsax != 0u || command.trxpos.dsay != 0u)
        return;
    uint32_t bpp = 0u;
    if (dpsm == GS_PSM_CT32)
        bpp = 4u;
    else if (dpsm == GS_PSM_CT16 || dpsm == GS_PSM_CT16S)
        bpp = 2u;
    else
        return;
    if (sizeBytes < pixels * bpp)
        return;
    PaletteUpload *slot = nullptr;
    for (uint32_t i = 0u; i < m_paletteUploadCount; ++i)
        if (m_paletteUploads[i].dbp == command.bitbltbuf.dbp && m_paletteUploads[i].dpsm == dpsm) {
            slot = &m_paletteUploads[i];
            break;
        }
    if (slot == nullptr) {
        if (m_paletteUploadCount >= 32u)
            return;
        slot = &m_paletteUploads[m_paletteUploadCount++];
        slot->dbp = command.bitbltbuf.dbp;
        slot->dpsm = dpsm;
    }
    slot->count = pixels;
    for (uint32_t i = 0u; i < pixels; ++i) {
        if (bpp == 4u) {
            std::memcpy(&slot->entries[i], data + static_cast<size_t>(i) * 4u, 4u);
        } else {
            uint16_t v = 0u;
            std::memcpy(&v, data + static_cast<size_t>(i) * 2u, 2u);
            slot->entries[i] = v;
        }
    }
}

void GsTextureCache::indexEntry(Entry &entry) {
    entry.texelPages.forEachSet(
        [&](uint32_t page) { m_texelByPage[page].push_back(&entry); });
    entry.clutPages.forEachSet(
        [&](uint32_t page) { m_clutByPage[page].push_back(&entry); });
}

void GsTextureCache::invalidate(const GsPageSet &pages, InvalidationSource source) {
    if (m_lastDeferredValid && (pages & m_lastDeferredClutPages).any())
        m_lastDeferredValid = false;
    // Mapping pages to texels belongs at consumption, not at each of the
    // movie's 896 tiny writes. Bitsets merge those writes without a page walk.
    static const bool sTraceInval = tol::env::present("TOL_TRACE_TEXINVAL");
    if (pages.none())
        return;
    if (pages.count() <= 32u) {
        // Touch only entries whose pages were written.
        pages.forEachSet([&](uint32_t page) {
            for (Entry *entry : m_texelByPage[page])
                entry->dirtyPages.set(page);
            for (Entry *entry : m_clutByPage[page])
                entry->clutDirty = true;
        });
        if (sTraceInval) {
            static uint32_t sClutHits = 0u;
            uint32_t hits = 0u;
            pages.forEachSet([&](uint32_t page) {
                hits += static_cast<uint32_t>(m_clutByPage[page].size());
            });
            if (hits != 0u) {
                sClutHits += hits;
                if (sClutHits <= 120u || (sClutHits % 200u) == 0u)
                    std::fprintf(stderr, "[texinval] clut hit #%u pages=%u\n", sClutHits,
                                 static_cast<unsigned>(pages.count()));
            }
        }
        return;
    }
    for (auto &[key, entry] : m_entries) {
        entry.dirtyPages |= entry.texelPages & pages;
        const bool clutHit = (entry.clutPages & pages).any();
        entry.clutDirty = entry.clutDirty || clutHit;
        if (sTraceInval && clutHit) {
            static uint32_t sClutHits = 0u;
            if (++sClutHits <= 120u || (sClutHits % 200u) == 0u)
                std::fprintf(stderr, "[texinval] clut hit #%u tbp0=%u psm=%u cbp=%u pages=%u\n",
                             sClutHits, key.tbp0, key.psm, key.cbp,
                             static_cast<unsigned>(pages.count()));
        }
    }
}

void GsTextureCache::invalidateDeferredDraw(const GsPageSet &pages) {
    pages.forEachSet([&](uint32_t page) {
        for (Entry *entry : m_deferredTexelByPage[page])
            entry->dirtyPages.set(page);
        for (Entry *entry : m_deferredClutByPage[page])
            entry->clutDirty = true;
    });
}

void GsTextureCache::invalidateCachedDraw(const GsPageSet &pages) {
    if (pages.none())
        return;
    if (pages.count() <= 32u) {
        pages.forEachSet([&](uint32_t page) {
            for (Entry *entry : m_texelByPage[page])
                if (!entry->deferred)
                    entry->dirtyPages.set(page);
            for (Entry *entry : m_clutByPage[page])
                if (!entry->deferred)
                    entry->clutDirty = true;
        });
        return;
    }
    for (auto &[key, entry] : m_entries) {
        (void)key;
        if (entry.deferred)
            continue;
        entry.dirtyPages |= entry.texelPages & pages;
        if ((entry.clutPages & pages).any())
            entry.clutDirty = true;
    }
}

void GsTextureCache::markTexelPages(const GsTextureKey &key, GsPageSet &pages) const {
    gsMarkPages(pages, key.tbp0, key.tbw, key.psm, key.width, key.height);
}

void GsTextureCache::markClutPages(const GsTextureKey &key, GsPageSet &pages) const {
    if (!gsIsIndexedPsm(key.psm))
        return;

    // The palette is a separate region and just as invalidatable: a game that
    // animates a CLUT rewrites it every frame while the indices stay put.
    const bool sixteenBitClut = key.cpsm == GS_PSM_CT16 || key.cpsm == GS_PSM_CT16S;
    const uint32_t entries = (key.csm == 0u && sixteenBitClut) ? 512u : 256u;
    const uint32_t clutWidth = (key.texclut & 0xffu) + 16u;
    const uint32_t clutHeight = ((key.texclut >> 16u) & 0xffffu) + (entries + 15u) / 16u;
    gsMarkPages(pages, key.cbp, std::max<uint32_t>(key.texclut & 0xffu, 1u), key.cpsm,
                clutWidth, clutHeight);
}

void GsTextureCache::markSourcePages(const GsTextureKey &key, GsPageSet &pages) const {
    markTexelPages(key, pages);
    markClutPages(key, pages);
}

bool GsTextureCache::evictionImminent() const {
    return m_entries.size() >= kMaxEntries;
}

GsPageSet GsTextureCache::sourcePagesFor(const GSDrawState &state) const {
    // The pages depend on the key alone, so the memo never goes stale.
    const GsTextureKey key = keyFor(state);
    if (!m_lastSourceValid || !(key == m_lastSourceKey)) {
        m_lastSourcePages.reset();
        markSourcePages(key, m_lastSourcePages);
        m_lastSourceKey = key;
        m_lastSourceValid = true;
    }
    return m_lastSourcePages;
}

GsPageSet GsTextureCache::clutPagesFor(const GSDrawState &state) const {
    GsPageSet pages;
    markClutPages(keyFor(state), pages);
    return pages;
}

bool GsTextureCache::textureTouchesPages(SDL_GPUTexture *texture, const GsPageSet &pages) const {
    if (texture == nullptr || pages.none())
        return false;
    for (const auto &[key, entry] : m_entries) {
        (void)key;
        if (entry.texture == texture)
            return (entry.pages & pages).any();
    }
    return false;
}

bool GsTextureCache::sourceTouchesPending(const GSDrawState &state, const GsPageSet &pendingPages,
                                          const uint64_t *pendingBlockBits, bool precise) const {
    const GsTextureKey key = keyFor(state);
    GsPageSet texelPages;
    markTexelPages(key, texelPages);
    // Texels are read through their own format; keep the page check conservative.
    if ((texelPages & pendingPages).any())
        return true;
    if (!gsIsIndexedPsm(key.psm))
        return false;
    GsPageSet clutPages;
    markClutPages(key, clutPages);
    if ((clutPages & pendingPages).none())
        return false;
    if (!precise || (key.cpsm & 0x3fu) != GS_PSM_CT32)
        return true;
    const uint32_t psm = key.psm & 0x3fu;
    const bool fourBit = psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    const uint32_t rows = fourBit ? 1u : 16u;
    const uint32_t originU = (key.texclut >> 8u) & 0xffu;
    const uint32_t originV = (key.texclut >> 16u) & 0xffffu;
    const uint32_t bw = std::max<uint32_t>(key.texclut & 0xffu, 1u);
    const uint32_t bx0 = originU >> 3u, bx1 = (originU + 15u) >> 3u;
    const uint32_t by0 = originV >> 3u, by1 = (originV + rows - 1u) >> 3u;
    for (uint32_t by = by0; by <= by1; ++by) {
        for (uint32_t bx = bx0; bx <= bx1; ++bx) {
            const uint32_t block = GSPSMCT32::addrPSMCT32(key.cbp, bw, bx * 8u, by * 8u) >> 8u;
            if (block < 16384u && (pendingBlockBits[block >> 6u] & (uint64_t{1} << (block & 63u))) != 0u)
                return true;
        }
    }
    return false;
}

bool GsTextureCache::gpuPaletteEligible(const GsTextureKey &key) {
    if (!gsIsIndexedPsm(key.psm))
        return false;
    // Small textures (the title's 16x16 palette sprites) are cheaper to remap
    // on the CPU and batch into the shared upload. The big atlas textures are
    // the ones whose whole-surface palette rewrite dominates a frame.
    static const bool sSmallGpuPalette = tol::env::present("TOL_SMALL_GPU_PALETTE");
    static const bool sNoGpuPalette = tol::env::present("TOL_NO_GPU_PALETTE");
    return !sNoGpuPalette &&
           (sSmallGpuPalette ||
            static_cast<uint64_t>(key.width) * key.height >= 65536u);
}

bool GsTextureCache::ensurePaletteTexture(Entry &entry, std::string &error) {
    if (entry.paletteTexture)
        return true;
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.width = 256u;
    info.height = 1u;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    entry.paletteTexture = SDL_CreateGPUTexture(m_device.handle(), &info);
    if (!entry.paletteTexture) {
        error = std::string("SDL_CreateGPUTexture(indexed palette): ") + SDL_GetError();
        return false;
    }
    return true;
}

void GsTextureCache::queuePaletteUpload(Entry &entry, const uint32_t *palette) {
    constexpr size_t kPaletteBytes = 256u * sizeof(uint32_t);
    PendingUpload pending;
    pending.texture = entry.paletteTexture;
    pending.region = {0u, 0u, 256u, 1u};
    pending.pixels.resize(kPaletteBytes);
    std::memcpy(pending.pixels.data(), palette, kPaletteBytes);
    for (PendingUpload &existing : m_pendingUploads) {
        if (existing.texture == pending.texture && existing.region.x0 == 0u &&
            existing.region.y0 == 0u && existing.region.x1 == 256u && existing.region.y1 == 1u) {
            existing.pixels = std::move(pending.pixels);
            return;
        }
    }
    m_pendingUploads.push_back(std::move(pending));
}

bool GsTextureCache::uploadIndices(const GsTextureKey &key, Entry &entry, const GsRegion &region,
                                   std::string &error) {
    if (!gpuPaletteEligible(key) || region.empty())
        return true;
    SDL_GPUDevice *device = m_device.handle();
    const bool fresh = entry.indices == nullptr;
    if (fresh) {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8_UNORM;
        info.width = key.width;
        info.height = key.height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        const bool rawSupported = m_device.index8RawIndexSupported();
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        if (rawSupported)
            info.usage |= SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        entry.indices = SDL_CreateGPUTexture(device, &info);
        entry.indicesRenderable = rawSupported && entry.indices != nullptr;
        if (!entry.indices && rawSupported) {
            info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
            entry.indices = SDL_CreateGPUTexture(device, &info);
            entry.indicesRenderable = false;
        }
        if (!entry.indices) {
            error = std::string("SDL_CreateGPUTexture(texture indices): ") + SDL_GetError();
            return false;
        }
    }

    const uint32_t width = region.width();
    const uint32_t height = region.height();
    PendingUpload pending;
    pending.texture = entry.indices;
    pending.region = region;
    pending.pixels.resize(static_cast<size_t>(width) * height);
    const uint32_t psm = key.psm & 0x3fu;
    for (uint32_t y = region.y0; y < region.y1; ++y) {
        uint8_t *row = pending.pixels.data() + static_cast<size_t>(y - region.y0) * width;
        switch (psm) {
        case GS_PSM_T8:
            gsReadRowP8(m_vram.data(), key.tbp0, key.tbw, region.x0, y, width, row);
            break;
        case GS_PSM_T8H:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH: {
            m_rawRow.resize(static_cast<size_t>(width) * 4u);
            auto *words = reinterpret_cast<uint32_t *>(m_rawRow.data());
            gsReadRowCT32(m_vram.data(), key.tbp0, key.tbw, region.x0, y, width,
                          reinterpret_cast<uint8_t *>(words));
            const uint32_t shift = psm == GS_PSM_T4HH ? 28u : 24u;
            const uint32_t mask = psm == GS_PSM_T8H ? 0xffu : 0x0fu;
            for (uint32_t x = 0u; x < width; ++x)
                row[x] = static_cast<uint8_t>((words[x] >> shift) & mask);
            break;
        }
        case GS_PSM_T4:
            gsReadRowP4(m_vram.data(), key.tbp0, key.tbw, region.x0, y, width, row);
            break;
        default:
            if (fresh) {
                SDL_ReleaseGPUTexture(device, entry.indices);
                entry.indices = nullptr;
            }
            return true;
        }
    }
    m_pendingUploads.push_back(std::move(pending));
    const bool whole = region.x0 == 0u && region.y0 == 0u && region.x1 >= key.width && region.y1 >= key.height;
    entry.indicesValid = !fresh || whole;
    return true;
}

GsTextureKey GsTextureCache::keyFor(const GSDrawState &state) {
    const GSTex0Reg &tex0 = state.context.tex0;

    GsTextureKey key{};
    key.tbp0 = tex0.tbp0;
    key.tbw = std::max<uint32_t>(tex0.tbw, 1u);
    key.psm = tex0.psm;
    key.width = std::max<uint32_t>(state.textureWidth, 1u);
    key.height = std::max<uint32_t>(state.textureHeight, 1u);
    key.cbp = tex0.cbp;
    key.cpsm = tex0.cpsm;
    key.csm = tex0.csm;
    key.csa = tex0.csa;
    key.texa = static_cast<uint32_t>(state.texa.ta0) |
               (state.texa.aem ? 0x100u : 0u) |
               (static_cast<uint32_t>(state.texa.ta1) << 16u);
    key.texclut = static_cast<uint32_t>(state.texclut.cbw) |
                  (static_cast<uint32_t>(state.texclut.cou) << 8u) |
                  (static_cast<uint32_t>(state.texclut.cov) << 16u);
    return key;
}

SDL_GPUTexture *GsTextureCache::acquire(const GSDrawState &state, std::string &error,
                                        DirectIndexedTexture *direct) {
    const GsTextureKey key = keyFor(state);
    if (direct)
        *direct = {};
    ++m_stats.lookups;
    const size_t slotIndex = GsTextureKeyHash{}(key) & (kKeyCacheSlots - 1u);
    KeyCacheSlot &slot = m_keyCache[slotIndex];
    Entry *foundEntry = nullptr;
    if (slot.entry != nullptr && slot.key == key) {
        foundEntry = slot.entry;
    } else if (auto found = m_entries.find(key); found != m_entries.end()) {
        foundEntry = &found->second;
        slot.key = key;
        slot.entry = foundEntry;
    }
    if (foundEntry != nullptr) {
        ++m_stats.hits;
        Entry &entry = *foundEntry;
        if (entry.dirtyPages.any()) {
            entry.pendingTexelPages |= entry.dirtyPages;
            const GsRegion texels = regionForPages(key, entry.dirtyPages);
            entry.dirty.merge(texels);
            entry.texelRegion.merge(texels);
            entry.dirtyPages.reset();
            entry.texelDirty = true;
        }
        if (entry.clutDirty) {
            if (!resolveSource(key, {}, error)) return nullptr;
            refreshClut(key, entry);
        }
        if (!entry.dirty.empty() && !update(key, entry, error))
            return nullptr;
        if (direct && gpuPaletteEligible(key) && entry.indices && entry.indicesValid &&
            entry.paletteTexture && entry.paletteValid) {
            direct->indices = entry.indices;
            direct->palette = entry.paletteTexture;
        }
        return entry.texture;
    }

    if (m_entries.size() >= kMaxEntries) {
        reset();
        ++m_stats.evictions;
    }

    Entry entry{};
    if (!build(key, entry, error))
        return nullptr;
    markSourcePages(key, entry.pages);
    markTexelPages(key, entry.texelPages);
    markClutPages(key, entry.clutPages);
    SDL_GPUTexture *texture = entry.texture;
    if (direct && gpuPaletteEligible(key) && entry.indices && entry.indicesValid &&
        entry.paletteTexture && entry.paletteValid) {
        direct->indices = entry.indices;
        direct->palette = entry.paletteTexture;
    }
    auto inserted = m_entries.emplace(key, std::move(entry)).first;
    indexEntry(inserted->second);
    slot.key = key;
    slot.entry = &inserted->second;
    return texture;
}

DeferredIndex8Status GsTextureCache::tryDeferredIndex8(const GSDrawState &state,
                                                       const GsPageSet &pendingPages,
                                                       bool allowPaletteUpdate,
                                                       DeferredIndex8Info &out, std::string &error) {
    const GsTextureKey key = keyFor(state);
    if ((key.psm & 0x3fu) != GS_PSM_T8 || (key.tbp0 & 31u) != 0u)
        return DeferredIndex8Status::Ineligible;
    auto found = m_entries.find(key);
    if (found == m_entries.end() && m_entries.size() >= kMaxEntries)
        return DeferredIndex8Status::Ineligible;
    Entry *foundEntry = nullptr;
    {
        const size_t slotIndex = GsTextureKeyHash{}(key) & (kKeyCacheSlots - 1u);
        if (m_keyCache[slotIndex].entry != nullptr && m_keyCache[slotIndex].key == key)
            foundEntry = m_keyCache[slotIndex].entry;
        else if (found != m_entries.end())
            foundEntry = &found->second;
    }
    GsSurface *target = nullptr;
    GsPageSet clutPages;
    bool clutClean = false;
    const bool cached = foundEntry != nullptr && foundEntry->deferredTargetValid;
    if (cached) {
        Entry &entry = *foundEntry;
        target = entry.deferredTarget;
        clutPages = entry.deferredClutPages;
        if (entry.clutDirty)
            entry.deferredClutClean = !m_targets.ownsAny(clutPages);
        clutClean = entry.deferredClutClean;
    } else if (m_lastDeferredValid && key == m_lastDeferredKey) {
        target = m_lastDeferredTarget;
        clutPages = m_lastDeferredClutPages;
        clutClean = m_lastDeferredClutClean;
    } else {
        GsPageSet texelPages;
        markTexelPages(key, texelPages);
        target = m_targets.nativeOwner(texelPages, true);
        if (!target)
            target = m_targets.samplingView(texelPages);
        if (!target) {
            m_lastDeferredValid = false;
            return DeferredIndex8Status::Ineligible;
        }
        markClutPages(key, clutPages);
        m_lastDeferredKey = key;
        m_lastDeferredTarget = target;
        m_lastDeferredClutPages = clutPages;
        m_lastDeferredClutClean = !m_targets.ownsAny(clutPages);
        clutClean = m_lastDeferredClutClean;
        m_lastDeferredValid = true;
    }
    if (target == nullptr || !clutClean || (clutPages & pendingPages).any())
        return DeferredIndex8Status::Ineligible;
    if (foundEntry != nullptr && (!foundEntry->renderable || !foundEntry->texture))
        return DeferredIndex8Status::Ineligible;
    if (foundEntry == nullptr) {
        Entry entry{};
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = key.width;
        info.height = key.height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        entry.texture = SDL_CreateGPUTexture(m_device.handle(), &info);
        if (!entry.texture) {
            error = std::string("SDL_CreateGPUTexture(indexed from target): ") + SDL_GetError();
            return DeferredIndex8Status::Ineligible;
        }
        entry.renderable = true;
        markSourcePages(key, entry.pages);
        markTexelPages(key, entry.texelPages);
        markClutPages(key, entry.clutPages);
        foundEntry = &m_entries.emplace(key, std::move(entry)).first->second;
        indexEntry(*foundEntry);
    }
    {
        const size_t slotIndex = GsTextureKeyHash{}(key) & (kKeyCacheSlots - 1u);
        m_keyCache[slotIndex].key = key;
        m_keyCache[slotIndex].entry = foundEntry;
    }
    Entry &entry = *foundEntry;
    if (!entry.deferredTargetValid) {
        entry.deferredTarget = target;
        entry.deferredClutPages = clutPages;
        entry.deferredClutClean = clutClean;
        entry.deferredTargetValid = true;
    }
    if (!entry.deferred) {
        entry.deferred = true;
        m_deferredEntries.push_back(&entry);
        entry.texelPages.forEachSet(
            [&](uint32_t page) { m_deferredTexelByPage[page].push_back(&entry); });
        entry.clutPages.forEachSet(
            [&](uint32_t page) { m_deferredClutByPage[page].push_back(&entry); });
    }
    m_lastDeferredKey = key;
    m_lastDeferredTarget = target;
    m_lastDeferredClutPages = clutPages;
    m_lastDeferredClutClean = clutClean;
    m_lastDeferredValid = true;
    const bool paletteStale = !entry.paletteValid || entry.clutDirty;
    entry.clutDirty = false;
    uint32_t palette[256] = {};
    uint64_t hash = entry.paletteHash;
    if (paletteStale) {
        buildPalette(key);
        const uint32_t count = std::min<uint32_t>(static_cast<uint32_t>(m_clutRgba.size()), 256u);
        if (count != 0u)
            std::memcpy(palette, m_clutRgba.data(), static_cast<size_t>(count) * 4u);
        hash = hashBytes(kHashSeed, reinterpret_cast<const uint8_t *>(palette), sizeof(palette));
    }
    if (!entry.paletteValid || entry.paletteHash != hash) {
        if (!allowPaletteUpdate) {
            out.palette = entry.paletteTexture;
            return DeferredIndex8Status::PaletteFlush;
        }
        if (!ensurePaletteTexture(entry, error))
            return DeferredIndex8Status::Ineligible;
        queuePaletteUpload(entry, palette);
        entry.paletteHash = hash;
        entry.paletteValid = true;
        entry.needsExpand = true;
    }
    out.texture = entry.texture;
    out.palette = entry.paletteTexture;
    out.source = target;
    out.pages = {key.tbp0 >> 5u, std::max<uint32_t>(key.tbw >> 1u, 1u), target->base >> 5u,
                 target->bufferWidth | (std::max<uint32_t>(target->scale, 1u) << 16u)};
    out.width = key.width;
    out.height = key.height;
    out.key = key;
    return DeferredIndex8Status::Ready;
}

bool GsTextureCache::deferredNeedsExpand(const GsTextureKey &key) const {
    auto found = m_entries.find(key);
    if (found == m_entries.end())
        return true;
    const Entry &entry = found->second;
    return entry.needsExpand || entry.dirtyPages.any() || !entry.dirty.empty() ||
           entry.clutDirty;
}

void GsTextureCache::markDeferredExpanded(const GsTextureKey &key) {
    auto found = m_entries.find(key);
    if (found == m_entries.end())
        return;
    Entry &entry = found->second;
    entry.needsExpand = false;
    entry.dirtyPages.reset();
    entry.dirty.clear();
    entry.texelRegion.clear();
    entry.texelDirty = false;
    entry.pendingTexelPages.reset();
    entry.clutDirty = false;
    entry.clutUploadPending = false;
}

void GsTextureCache::markDeferredSampled(const GsTextureKey &key) {
    auto found = m_entries.find(key);
    if (found == m_entries.end())
        return;
    Entry &entry = found->second;
    // Entries that also own an R8 index cache keep their dirty flags so the
    // normal update path can patch that cache before a non-deferred draw.
    if (entry.indices)
        return;
    entry.dirtyPages.reset();
    entry.dirty.clear();
    entry.texelRegion.clear();
    entry.texelDirty = false;
    entry.pendingTexelPages.reset();
    entry.clutDirty = false;
    entry.clutUploadPending = false;
    // The fallback RGBA texture was not expanded; if a self-target draw later
    // needs it, it must expand first.
    entry.needsExpand = true;
}

// Expands one texel rectangle into m_staging as tightly packed RGBA8 rows of
// region.width() pixels, and returns the hash of the raw texels it read.
//
// Three fast paths carry everything TOL draws during boot: CT32/Z32 store
// straight into staging (the raw word is the RGBA byte sequence), P8 resolves
// the palette once and indexes it per texel, and the P8H/P4H* family reads
// its row through the CT32 layout and shifts the index out of each word. The
// per-pixel path below remains for every other PSM; it is correct for all of
// them and none of them is hot on this game.
void GsTextureCache::buildPalette(const GsTextureKey &key) {
    const TexaState texa = unpackTexa(key.texa);
    const uint32_t clutWidth = std::max<uint32_t>(key.texclut & 0xffu, 1u);
    const uint32_t clutOriginU = (key.texclut >> 8u) & 0xffu;
    const uint32_t clutOriginV = (key.texclut >> 16u) & 0xffffu;
    const uint32_t psm = key.psm & 0x3fu;
    const bool fourBit = psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    const uint32_t count = fourBit ? 16u : 256u;
    m_clutRgba.resize(count);

    uint32_t rawValues[256] = {};
    uint32_t nonzero = 0u;
    for (uint32_t raw = 0u; raw < count; ++raw) {
        const uint32_t clutIndex = resolveClutIndex(raw, key.cpsm, key.csm, key.csa, key.psm);
        const uint32_t entryX = clutIndex & 0x0fu;
        const uint32_t entryY = clutIndex >> 4u;
        const uint32_t clutX = clutOriginU + entryX;
        const uint32_t clutY = clutOriginV + entryY;
        rawValues[raw] = m_vram.read(key.cpsm, key.cbp, clutWidth, clutX, clutY);
        if (rawValues[raw] != 0u)
            ++nonzero;
    }
    if (nonzero == 0u) {
        for (uint32_t i = 0u; i < m_paletteUploadCount; ++i) {
            const PaletteUpload &up = m_paletteUploads[i];
            if (up.dbp == key.cbp && up.dpsm == (key.cpsm & 0x3fu) && up.count >= count) {
                uint32_t cachedNonzero = 0u;
                for (uint32_t raw = 0u; raw < count; ++raw)
                    if (up.entries[raw] != 0u)
                        ++cachedNonzero;
                if (cachedNonzero != 0u) {
                    for (uint32_t raw = 0u; raw < count; ++raw)
                        rawValues[raw] = up.entries[raw];
                }
                break;
            }
        }
    }
    for (uint32_t raw = 0u; raw < count; ++raw) {
        const uint32_t entryValue = rawValues[raw];
        uint32_t color = 0u;
        switch (key.cpsm & 0x3fu) {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            color = applyTexa(texa, key.cpsm, rgba5551To8888(entryValue));
            break;
        default:
            color = applyTexa(texa, key.cpsm, entryValue);
            break;
        }
        m_clutRgba[raw] = color;
    }
}

uint64_t GsTextureCache::expand(const GsTextureKey &key, const GsRegion &region) {
    const TexaState texa = unpackTexa(key.texa);
    const uint32_t clutWidth = std::max<uint32_t>(key.texclut & 0xffu, 1u);
    const uint32_t clutOriginU = (key.texclut >> 8u) & 0xffu;
    const uint32_t clutOriginV = (key.texclut >> 16u) & 0xffffu;
    const bool indexed = gsIsIndexedPsm(key.psm);
    const uint32_t regionWidth = region.width();
    const uint32_t regionHeight = region.height();
    const uint32_t psm = key.psm & 0x3fu;

    m_staging.resize(static_cast<size_t>(regionWidth) * regionHeight * 4u);
    uint64_t texelHash =
        hashStep(hashStep(hashStep(kHashSeed, key.width), key.height), key.psm);

    // The palette resolved to final RGBA once per expand, so the texel loop is
    // a load and a store. A per-pixel swizzled palette read here was the
    // single most expensive thing in the old loop.
    if (indexed)
        buildPalette(key);

    const bool rowIsWords = psm == GS_PSM_CT32 || psm == GS_PSM_Z32 ||
                            psm == GS_PSM_T8H || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    m_rawRow.resize(static_cast<size_t>(regionWidth) * (rowIsWords ? 4u : 1u));
    m_idxRow.resize(regionWidth);

    for (uint32_t y = region.y0; y < region.y1; ++y) {
        uint8_t *row =
            m_staging.data() + static_cast<size_t>(y - region.y0) * regionWidth * 4u;
        switch (psm) {
        case GS_PSM_CT32:
        case GS_PSM_Z32: {
            // The raw word is the RGBA byte sequence; TEXA does not apply.
            if (psm == GS_PSM_Z32)
                GSMem::ReadRowZ32(m_vram.data(), key.tbp0, key.tbw, region.x0, y, regionWidth, row);
            else
                gsReadRowCT32(m_vram.data(), key.tbp0, key.tbw, region.x0, y, regionWidth, row);
            texelHash = hashBytes(texelHash, row, static_cast<size_t>(regionWidth) * 4u);
            continue;
        }
        case GS_PSM_T8: {
            uint8_t *raw = m_rawRow.data();
            gsReadRowP8(m_vram.data(), key.tbp0, key.tbw, region.x0, y, regionWidth, raw);
            texelHash = hashBytes(texelHash, raw, regionWidth);
            for (uint32_t x = 0u; x < regionWidth; ++x)
                std::memcpy(row + static_cast<size_t>(x) * 4u, &m_clutRgba[raw[x]], 4u);
            continue;
        }
        case GS_PSM_T8H:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH: {
            // Indices ride in a 32-bit layout: read the row as CT32 words and
            // shift each index out. All the index bits are inside the pixel's
            // own word, so the +3-byte read offset the per-pixel path uses is
            // not needed here.
            uint32_t *words = reinterpret_cast<uint32_t *>(m_rawRow.data());
            uint8_t *raw = m_idxRow.data();
            gsReadRowCT32(m_vram.data(), key.tbp0, key.tbw, region.x0, y, regionWidth,
                          reinterpret_cast<uint8_t *>(words));
            const uint32_t shift = psm == GS_PSM_T4HH ? 28u : 24u;
            const uint32_t mask = psm == GS_PSM_T8H ? 0xffu : 0x0fu;
            for (uint32_t x = 0u; x < regionWidth; ++x)
                raw[x] = static_cast<uint8_t>((words[x] >> shift) & mask);
            if (psm == GS_PSM_T8H) {
                texelHash = hashBytes(texelHash, raw, regionWidth);
            } else {
                // Two nibbles per byte, low first, so the packed stream stays
                // the hash input.
                const uint32_t pairs = (regionWidth + 1u) / 2u;
                for (uint32_t p = 0u; p < pairs; ++p)
                    raw[p] = static_cast<uint8_t>(raw[p * 2u] |
                                                  ((p * 2u + 1u < regionWidth
                                                        ? raw[p * 2u + 1u]
                                                        : 0u)
                                                   << 4u));
                texelHash = hashBytes(texelHash, raw, pairs);
            }
            for (uint32_t x = 0u; x < regionWidth; ++x) {
                const uint32_t index = (words[x] >> shift) & mask;
                std::memcpy(row + static_cast<size_t>(x) * 4u, &m_clutRgba[index], 4u);
            }
            continue;
        }
        default:
            break;
        }

        // Formats with no fast path: one swizzled read and one hash word per
        // pixel, exactly as before.
        for (uint32_t x = region.x0; x < region.x1; ++x) {
            const uint32_t raw = m_vram.read(key.psm, key.tbp0, key.tbw, x, y);
            texelHash = hashStep(texelHash, raw);
            uint32_t color = 0u;

            if (indexed) {
                color = m_clutRgba[raw % m_clutRgba.size()];
            } else {
                switch (psm) {
                case GS_PSM_CT16:
                case GS_PSM_CT16S:
                case GS_PSM_Z16:
                case GS_PSM_Z16S:
                    color = applyTexa(texa, GS_PSM_CT16, rgba5551To8888(raw));
                    break;
                default:
                    color = applyTexa(texa, key.psm, raw);
                    break;
                }
            }

            const size_t offset = static_cast<size_t>(x - region.x0) * 4u;
            row[offset] = static_cast<uint8_t>(color);
            row[offset + 1u] = static_cast<uint8_t>(color >> 8u);
            row[offset + 2u] = static_cast<uint8_t>(color >> 16u);
            row[offset + 3u] = static_cast<uint8_t>(color >> 24u);
        }
    }
    return texelHash;
}

// Which texels of a texture a set of local-memory pages covers. Same geometry
// as GsTargetCache::regionForPages, applied to a texture's own base and width.
GsRegion GsTextureCache::regionForPages(const GsTextureKey &key,
                                        const GsPageSet &pages) const {
    GsRegion region{};
    const GsPageExtent extent = gsPageExtent(key.psm);
    if (!extent.valid())
        return {0u, 0u, key.width, key.height};

    const uint32_t pixelsPerRow = std::max<uint32_t>(key.tbw, 1u) * 64u;
    const uint32_t pagesPerRow = std::max<uint32_t>(pixelsPerRow / extent.width, 1u);
    const uint32_t basePage = key.tbp0 >> 5u;
    const uint32_t pageRows = (key.height + extent.height - 1u) / extent.height;
    const uint32_t pageColumns = (key.width + extent.width - 1u) / extent.width;

    for (uint32_t row = 0u; row < pageRows; ++row) {
        for (uint32_t column = 0u; column < pageColumns; ++column) {
            const uint32_t page = (basePage + row * pagesPerRow + column) % kGsPageCount;
            const bool tailHit = (key.tbp0 & 31u) != 0u &&
                                 pages.test((page + 1u) % kGsPageCount);
            if (!pages.test(page) && !tailHit)
                continue;
            GsRegion cell{column * extent.width, row * extent.height,
                          std::min((column + 1u) * extent.width, key.width),
                          std::min((row + 1u) * extent.height, key.height)};
            region.merge(cell);
        }
    }
    return region;
}

// Transfer buffers come back once their fence completes. Reaping happens on
// take; the common case never waits because by the time a buffer is wanted
// again the previous upload has long finished.
SDL_GPUTransferBuffer *GsTextureCache::takeUploadBuffer(size_t bytes) {
    SDL_GPUDevice *device = m_device.handle();
    for (UploadBuffer &slot : m_uploadPool) {
        if (slot.fence != nullptr && SDL_QueryGPUFence(device, slot.fence)) {
            SDL_ReleaseGPUFence(device, slot.fence);
            slot.fence = nullptr;
        }
    }
    for (UploadBuffer &slot : m_uploadPool) {
        if (slot.fence == nullptr && slot.bytes >= bytes)
            return slot.buffer;
    }

    SDL_GPUTransferBufferCreateInfo transferInfo{};
    transferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    transferInfo.size = static_cast<uint32_t>(bytes);
    SDL_GPUTransferBuffer *buffer = SDL_CreateGPUTransferBuffer(device, &transferInfo);
    if (buffer)
        m_uploadPool.push_back(UploadBuffer{buffer, nullptr, bytes});
    return buffer;
}

void GsTextureCache::recycleUploadBuffer(SDL_GPUTransferBuffer *buffer, SDL_GPUFence *fence) {
    for (UploadBuffer &slot : m_uploadPool) {
        if (slot.buffer == buffer) {
            slot.fence = fence;
            return;
        }
    }
}

void GsTextureCache::releaseUploadPool() {
    if (!m_device.valid())
        return;
    SDL_GPUDevice *device = m_device.handle();
    for (UploadBuffer &slot : m_uploadPool) {
        if (slot.fence != nullptr)
            SDL_ReleaseGPUFence(device, slot.fence);
        SDL_ReleaseGPUTransferBuffer(device, slot.buffer);
    }
    m_uploadPool.clear();
    if (m_uploadBatch)
        SDL_ReleaseGPUTransferBuffer(device, m_uploadBatch);
    m_uploadBatch = nullptr;
    m_uploadBatchCapacity = 0u;
}

bool GsTextureCache::uploadRegion(SDL_GPUTexture *texture, const GsRegion &region,
                                  std::string &error) {
    (void)error;
    if (region.empty() || texture == nullptr)
        return true;
    const size_t bytes = static_cast<size_t>(region.width()) * region.height() * 4u;
    PendingUpload pending;
    pending.texture = texture;
    pending.region = region;
    pending.pixels.assign(m_staging.data(), m_staging.data() + bytes);
    // Coalesce repeated patches of the same texture region before the flush.
    for (PendingUpload &existing : m_pendingUploads) {
        if (existing.texture == texture && existing.region.x0 == region.x0 &&
            existing.region.y0 == region.y0 && existing.region.x1 == region.x1 &&
            existing.region.y1 == region.y1) {
            existing.pixels = std::move(pending.pixels);
            return true;
        }
    }
    m_pendingUploads.push_back(std::move(pending));
    return true;
}

bool GsTextureCache::recordPendingUploads(SDL_GPUCommandBuffer *commands, std::string &error) {
    if (m_pendingUploads.empty())
        return true;
    if (!m_device.valid()) {
        m_pendingUploads.clear();
        return true;
    }
    SDL_GPUDevice *device = m_device.handle();
    static const auto align256 = [](size_t bytes) { return (bytes + 255u) & ~size_t(255u); };
    uint64_t totalBytes = 0u;
    for (const PendingUpload &pending : m_pendingUploads)
        totalBytes += align256(pending.pixels.size());
    if (totalBytes == 0u || totalBytes > 0xFFFFFFFFull) {
        error = "texture pending upload batch is too large";
        return false;
    }
    if (!m_uploadBatch || m_uploadBatchCapacity < totalBytes) {
        if (m_uploadBatch)
            SDL_ReleaseGPUTransferBuffer(device, m_uploadBatch);
        SDL_GPUTransferBufferCreateInfo transferInfo{};
        transferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        transferInfo.size = static_cast<uint32_t>(std::max<size_t>(totalBytes, 256u * 1024u));
        m_uploadBatch = SDL_CreateGPUTransferBuffer(device, &transferInfo);
        m_uploadBatchCapacity = m_uploadBatch ? transferInfo.size : 0u;
        if (!m_uploadBatch) {
            error = std::string("SDL_CreateGPUTransferBuffer(texture batch): ") + SDL_GetError();
            return false;
        }
    }
    // Cycled so a batch the GPU has not finished reading keeps its contents.
    auto *mapped = static_cast<uint8_t *>(SDL_MapGPUTransferBuffer(device, m_uploadBatch, true));
    if (!mapped) {
        error = std::string("SDL_MapGPUTransferBuffer(texture batch): ") + SDL_GetError();
        return false;
    }
    std::vector<uint32_t> offsets;
    offsets.reserve(m_pendingUploads.size());
    uint32_t offset = 0u;
    for (const PendingUpload &pending : m_pendingUploads) {
        offsets.push_back(offset);
        std::memcpy(mapped + offset, pending.pixels.data(), pending.pixels.size());
        offset += static_cast<uint32_t>(align256(pending.pixels.size()));
    }
    SDL_UnmapGPUTransferBuffer(device, m_uploadBatch);
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        error = std::string("SDL_BeginGPUCopyPass(texture batch): ") + SDL_GetError();
        return false;
    }
    for (size_t i = 0u; i < m_pendingUploads.size(); ++i) {
        const PendingUpload &pending = m_pendingUploads[i];
        SDL_GPUTextureTransferInfo source{};
        source.transfer_buffer = m_uploadBatch;
        source.offset = offsets[i];
        source.pixels_per_row = pending.region.width();
        source.rows_per_layer = pending.region.height();
        SDL_GPUTextureRegion destination{};
        destination.texture = pending.texture;
        destination.x = pending.region.x0;
        destination.y = pending.region.y0;
        destination.w = pending.region.width();
        destination.h = pending.region.height();
        destination.d = 1u;
        SDL_UploadToGPUTexture(copy, &source, &destination, false);
    }
    SDL_EndGPUCopyPass(copy);
    m_pendingUploads.clear();
    return true;
}

bool GsTextureCache::recordPendingExpansions(SDL_GPUCommandBuffer *commands, std::string &error) {
    if (m_pendingExpansions.empty())
        return true;
    std::vector<PendingExpansion> expansions;
    expansions.swap(m_pendingExpansions);
    for (const PendingExpansion &expansion : expansions) {
        if (!m_device.recordExpandIndexedFromIndices(
                commands, expansion.indices, expansion.palette, expansion.destination,
                expansion.width, expansion.height, expansion.region, error))
            return false;
    }
    return true;
}

bool GsTextureCache::recordPendingIndexExpansions(SDL_GPUCommandBuffer *commands,
                                                  std::string &error) {
    if (m_pendingIndexExpansions.empty())
        return true;
    std::vector<PendingIndexExpansion> expansions;
    expansions.swap(m_pendingIndexExpansions);
    for (const PendingIndexExpansion &expansion : expansions) {
        if (!m_device.recordExpandIndexedRaw(commands, expansion.source, expansion.destination,
                                             expansion.width, expansion.height,
                                             expansion.region, expansion.pages, error))
            return false;
    }
    return true;
}

bool GsTextureCache::flushPendingIndexExpansions(std::string &error) {
    if (m_pendingIndexExpansions.empty())
        return true;
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(m_device.handle());
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(indexed raw expansion): ") +
                SDL_GetError();
        return false;
    }
    if (!recordPendingIndexExpansions(commands, error)) {
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    if (!SDL_SubmitGPUCommandBuffer(commands)) {
        error = std::string("SDL_SubmitGPUCommandBuffer(indexed raw expansion): ") +
                SDL_GetError();
        return false;
    }
    return true;
}

bool GsTextureCache::flushPendingExpansions(std::string &error) {
    if (m_pendingExpansions.empty())
        return true;
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(m_device.handle());
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(indexed expansion): ") + SDL_GetError();
        return false;
    }
    if (!recordPendingExpansions(commands, error)) {
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    if (!SDL_SubmitGPUCommandBuffer(commands)) {
        error = std::string("SDL_SubmitGPUCommandBuffer(indexed expansion): ") + SDL_GetError();
        return false;
    }
    return true;
}

bool GsTextureCache::flushPendingUploads(std::string &error) {
    if (m_pendingUploads.empty())
        return true;
    if (!m_device.valid()) {
        m_pendingUploads.clear();
        return true;
    }
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(m_device.handle());
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(texture batch): ") + SDL_GetError();
        return false;
    }
    if (!recordPendingUploads(commands, error)) {
        SDL_CancelGPUCommandBuffer(commands);
        return false;
    }
    if (!SDL_SubmitGPUCommandBuffer(commands)) {
        error = std::string("SDL_SubmitGPUCommandBuffer(texture batch): ") + SDL_GetError();
        return false;
    }
    return true;
}

// Hash of the palette window this texture's indices resolve into: only the
// entries the CLUT resolution can actually reach, CSA window included.
uint64_t GsTextureCache::hashClutWindow(const GsTextureKey &key) const {
    const uint32_t clutWidth = std::max<uint32_t>(key.texclut & 0xffu, 1u);
    const uint32_t clutOriginU = (key.texclut >> 8u) & 0xffu;
    const uint32_t clutOriginV = (key.texclut >> 16u) & 0xffffu;
    const bool sixteenBitClut = key.cpsm == GS_PSM_CT16 || key.cpsm == GS_PSM_CT16S;
    const uint32_t entries = ((key.psm & 0x3fu) == GS_PSM_T4 ||
                              (key.psm & 0x3fu) == GS_PSM_T4HL ||
                              (key.psm & 0x3fu) == GS_PSM_T4HH)
                                 ? 16u
                                 : (sixteenBitClut ? 512u : 256u);
    uint64_t clutHash = hashStep(hashStep(kHashSeed, key.cpsm), key.csm);
    for (uint32_t index = 0u; index < entries; ++index) {
        const uint32_t resolved =
            resolveClutIndex(index, key.cpsm, key.csm, key.csa, key.psm);
        const uint32_t clutX = clutOriginU + (resolved & 0x0fu);
        const uint32_t clutY = clutOriginV + (resolved >> 4u);
        clutHash = hashStep(clutHash, m_vram.read(key.cpsm, key.cbp, clutWidth, clutX, clutY));
    }
    return clutHash;
}

// A palette-page write landed. Re-hash the window: when it is unchanged --
// games re-upload the same CLUT every frame -- this is the whole cost of the
// write. When it moved, every expanded colour is stale, so the whole texture
// re-expands on next use.
void GsTextureCache::refreshClut(const GsTextureKey &key, Entry &entry) {
    entry.clutDirty = false;
    if (!gsIsIndexedPsm(key.psm))
        return;
    const uint64_t clutHash = hashClutWindow(key);
    if (clutHash == entry.identity.clut)
        return;
    entry.identity.clut = clutHash;
    entry.clutUploadPending = true;
    entry.dirty.merge(GsRegion{0u, 0u, key.width, key.height});
}

// Patches the texels a host write touched, instead of discarding a texture and
// re-expanding all of it. On the TOL movie path the written region is a small
// fraction of a 512x512 texture, and rebuilding it was the dominant cost.
bool GsTextureCache::resolveSource(const GsTextureKey &key, const GsRegion &region,
                                  std::string &error) {
    GsPageSet conservative;
    markSourcePages(key, conservative);
    if (!m_targets.ownsAny(conservative)) return true;

    GsPageSet pages;
    if (key.psm == GS_PSM_CT32 || key.psm == GS_PSM_CT24 ||
        key.psm == GS_PSM_T8H || key.psm == GS_PSM_T4HL || key.psm == GS_PSM_T4HH) {
        m_targets.markReadPagesCt32(pages, key.tbp0, key.tbw, region);
    } else if (!region.empty()) {
        gsMarkPages(pages, key.tbp0, key.tbw, key.psm,
                    region.width(), region.height(), region.x0, region.y0);
    }
    markClutReads(key, pages);
    return m_targets.resolve(pages, error);
}

void GsTextureCache::markClutReads(const GsTextureKey &key, GsPageSet &pages) const {
    if (!gsIsIndexedPsm(key.psm))
        return;
    if (key.cpsm != GS_PSM_CT32 && key.cpsm != GS_PSM_CT24) {
        markClutPages(key, pages);
        return;
    }
    // Palette words the CPU wrote itself are already right in local memory.
    const bool fourBit = key.psm == GS_PSM_T4 || key.psm == GS_PSM_T4HL || key.psm == GS_PSM_T4HH;
    const uint32_t count = fourBit ? 16u : 256u;
    const uint32_t bw = std::max<uint32_t>(key.texclut & 0xffu, 1u);
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t index = resolveClutIndex(i, key.cpsm, key.csm, key.csa, key.psm);
        const uint32_t x = ((key.texclut >> 8u) & 0xffu) + (index & 15u);
        const uint32_t y = (key.texclut >> 16u) + (index >> 4u);
        m_targets.markReadPagesCt32(pages, key.cbp, bw, {x, y, x + 1u, y + 1u});
    }
}

bool GsTextureCache::expandFromTarget(const GsTextureKey &key, Entry &entry, GsRegion region,
                                      bool &handled, std::string &error) {
    handled = false;
    if ((key.psm & 0x3fu) != GS_PSM_T8 || (key.tbp0 & 31u) != 0u)
        return true;
    GsPageSet texelPages;
    markTexelPages(key, texelPages);
    GsSurface *target = m_targets.nativeOwner(texelPages, true);
    if (!target)
        return true;

    // The palette is still read on the CPU; only the texels come from the target.
    GsPageSet clutPages;
    markClutReads(key, clutPages);
    if (!m_targets.resolve(clutPages, error))
        return false;
    {
        SDL_GPUCommandBuffer *cmds = m_externalCommands ? m_externalCommands() : nullptr;
        if (!m_targets.refresh(*target, error, cmds))
            return false;
    }
    buildPalette(key);

    if (!entry.renderable) {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = key.width;
        info.height = key.height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        SDL_GPUTexture *texture = SDL_CreateGPUTexture(m_device.handle(), &info);
        if (!texture) {
            error = std::string("SDL_CreateGPUTexture(indexed from target): ") + SDL_GetError();
            return false;
        }
        if (entry.texture)
            SDL_ReleaseGPUTexture(m_device.handle(), entry.texture);
        entry.texture = texture;
        entry.renderable = true;
        region = {0u, 0u, key.width, key.height};
    }

    const SDL_Rect rect{int(region.x0), int(region.y0), int(region.width()), int(region.height())};
    const std::array<uint32_t, 4> pages{key.tbp0 >> 5u, std::max<uint32_t>(key.tbw >> 1u, 1u),
                                        target->base >> 5u,
                                        target->bufferWidth | (std::max(target->scale, 1u) << 16u)};
    if (!m_device.expandIndexed8(target->texture, m_clutRgba.data(), entry.texture, key.width,
                                 key.height, rect, pages, error, m_externalCommands ? m_externalCommands() : nullptr))
        return false;
    ++m_stats.expandedFromTargets;
    handled = true;
    checkAgainstCpu(key, entry, region);
    return true;
}

// TOL_GFX_CHECK_GPU_TEXTURES=1 rebuilds every texture expandFromTarget made
// the old way, reading the target back, and reports texels that differ. It
// stalls on every readback, so it is for checking changes, not for play.
void GsTextureCache::checkAgainstCpu(const GsTextureKey &key, Entry &entry, const GsRegion &region) {
    static const bool enabled = tol::env::present("TOL_GFX_CHECK_GPU_TEXTURES");
    if (!enabled)
        return;
    std::vector<uint8_t> gpu;
    std::string error;
    if (!m_device.downloadTexture(entry.texture, key.width, key.height, gpu, error) ||
        !resolveSource(key, region, error)) {
        std::fprintf(stderr, "[texture-check] %s\n", error.c_str());
        return;
    }
    expand(key, region);
    uint64_t differing = 0u;
    for (uint32_t y = region.y0; y < region.y1; ++y)
        for (uint32_t x = region.x0; x < region.x1; ++x)
            differing += std::memcmp(gpu.data() + (size_t(y) * key.width + x) * 4u,
                                     m_staging.data() + (size_t(y - region.y0) * region.width() + (x - region.x0)) * 4u,
                                     4u) != 0;
    std::fprintf(stderr, "[texture-check] tbp=%05x %ux%u from target: %llu of %llu texels differ\n", key.tbp0,
                 key.width, key.height, static_cast<unsigned long long>(differing),
                 static_cast<unsigned long long>(region.width()) * region.height());
}

bool GsTextureCache::update(const GsTextureKey &key, Entry &entry, std::string &error) {
    const GsRegion region = entry.dirty;
    if (region.empty() || !entry.texture)
        return true;
    struct TexProf {
        uint32_t tbp0 = 0, psm = 0, w = 0, h = 0;
        uint64_t calls = 0, texels = 0, resolveNs = 0, uploadIdxNs = 0, palNs = 0,
                 expandNs = 0, uploadNs = 0, fromTarget = 0, directIdx = 0;
    };
    static TexProf sProf[32];
    static uint32_t sProfCount = 0u;
    static uint64_t sProfCalls = 0u;
    static uint32_t sProfFresh = 0u;
    TexProf *prof = nullptr;
    static const bool sProfTex = tol::env::present("TOL_PROF_TEX");
    if (sProfTex) {
        for (uint32_t i = 0u; i < sProfCount; ++i)
            if (sProf[i].tbp0 == key.tbp0 && sProf[i].w == key.width && sProf[i].h == key.height) {
                prof = &sProf[i];
                break;
            }
        if (prof == nullptr && sProfCount < 32u) {
            prof = &sProf[sProfCount++];
            prof->tbp0 = key.tbp0;
            prof->psm = key.psm;
            prof->w = key.width;
            prof->h = key.height;
        }
        if (prof) {
            ++sProfCalls;
            ++prof->calls;
            prof->texels += uint64_t(region.width()) * region.height();
        }
    }
    auto nsNow = [] { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count()); };
    auto reportProf = [&]() {
        if (!prof || sProfCalls < 200u || (sProfCalls % 200u) != 0u)
            return;
        static auto sLastProf = std::chrono::steady_clock::now();
        const auto nowProf = std::chrono::steady_clock::now();
        const double dtProf = std::chrono::duration<double>(nowProf - sLastProf).count();
        sLastProf = nowProf;
        std::fprintf(stderr, "[texprof] dt=%.2fs total=%u", dtProf, sProfCount);
        for (uint32_t i = 0u; i < sProfCount; ++i) {
            const TexProf &p = sProf[i];
            if (p.calls == 0u)
                continue;
            std::fprintf(stderr,
                         "\n  tbp0=%u psm=%u %ux%u calls=%llu Ktexels=%llu resolve=%.1fms "
                         "uploadIdx=%.1fms pal=%.1fms expand=%.1fms upload=%.1fms",
                         p.tbp0, p.psm, p.w, p.h, static_cast<unsigned long long>(p.calls),
                         static_cast<unsigned long long>(p.texels / 1024u),
                         p.resolveNs / 1e6, p.uploadIdxNs / 1e6, p.palNs / 1e6,
                         p.expandNs / 1e6, p.uploadNs / 1e6);
            sProf[i].calls = 0u;
            sProf[i].texels = 0u;
            sProf[i].resolveNs = 0u;
            sProf[i].uploadIdxNs = 0u;
            sProf[i].palNs = 0u;
            sProf[i].expandNs = 0u;
            sProf[i].uploadNs = 0u;
            sProf[i].directIdx = 0u;
        }
        std::fprintf(stderr, "\n");
        sProfCalls = 0u;
    };
    if (traceTexUpd() && watch::frameNumber() >= 2040u && watch::frameNumber() <= 2042u)
    {
        static uint32_t sUpdateLogs = 0u;
        ++sUpdateLogs;
        std::fprintf(stderr,
                     "[texupdate] f=%u #%u tbp0=%u tbw=%u psm=%u cbp=%u %ux%u region=[%u,%u..%u,%u]\n",
                     watch::frameNumber(), sUpdateLogs, key.tbp0, key.tbw, key.psm, key.cbp, key.width,
                     key.height, region.x0, region.y0, region.x1, region.y1);
    }
    if (gpuPaletteEligible(key) && entry.indicesValid && entry.indices) {
        // Keep the cached index image current from local memory, then let the
        // GPU remap indices to RGBA. A changed CLUT recolours the whole
        // texture; a texel-only change just re-expands that region.
        const bool paletteChanged = entry.clutUploadPending;
        GsRegion changed = paletteChanged ? GsRegion{0u, 0u, key.width, key.height}
                                          : entry.texelRegion;
        if (changed.empty())
            changed = region;
        const bool hasTexelDirty = entry.pendingTexelPages.any() || !entry.texelRegion.empty();
        if (hasTexelDirty) {
            // Split the invalidated pages into tight page-row runs instead of
            // re-uploading the bounding box of scattered pages.
            std::vector<GsRegion> rects;
            GsPageSet resolvePages;
            const GsPageExtent extent = gsPageExtent(key.psm);
            const uint32_t pixelsPerRow = std::max<uint32_t>(key.tbw, 1u) * 64u;
            const uint32_t pagesPerRow =
                extent.valid() ? std::max<uint32_t>(pixelsPerRow / extent.width, 1u) : 0u;
            const uint32_t pageRows =
                extent.valid() ? (key.height + extent.height - 1u) / extent.height : 0u;
            const bool canSplit = (key.tbp0 & 31u) == 0u && entry.pendingTexelPages.any() &&
                                  extent.valid() && pagesPerRow != 0u &&
                                  pagesPerRow * pageRows <= kGsPageCount;
            if (canSplit) {
                const uint32_t basePage = (key.tbp0 >> 5u) % kGsPageCount;
                std::vector<uint32_t> relPages;
                entry.pendingTexelPages.forEachSet([&](uint32_t page) {
                    const uint32_t rel = (page + kGsPageCount - basePage) % kGsPageCount;
                    if (rel < pagesPerRow * pageRows)
                        relPages.push_back(rel);
                });
                std::sort(relPages.begin(), relPages.end());
                const bool rawPsm = (key.psm & 0x3fu) == GS_PSM_T8 ||
                                    (key.psm & 0x3fu) == GS_PSM_T4;
                static const bool sRawDisabled = tol::env::present("TOL_NO_RAW_INDEX");
                const bool gpuExpand = entry.indicesRenderable && entry.indices != nullptr &&
                                       rawPsm && !sRawDisabled;
                std::vector<uint32_t> cpuPagesRel;
                if (gpuExpand) {
                    size_t i = 0u;
                    while (i < relPages.size()) {
                        const uint32_t rel = relPages[i];
                        const uint32_t page = (basePage + rel) % kGsPageCount;
                        GsSurface *owner = m_targets.pageOwner(page);
                        if (owner == nullptr || owner->texture == nullptr || owner->undefined ||
                            !owner->cpuPatches.empty()) {
                            cpuPagesRel.push_back(rel);
                            ++i;
                            continue;
                        }
                        const uint32_t row = rel / pagesPerRow;
                        const uint32_t col = rel % pagesPerRow;
                        size_t run = 1u;
                        while (i + run < relPages.size() && relPages[i + run] == rel + run &&
                               relPages[i + run] / pagesPerRow == row) {
                            const uint32_t nextPage =
                                (basePage + relPages[i + run]) % kGsPageCount;
                            GsSurface *nextOwner = m_targets.pageOwner(nextPage);
                            if (nextOwner != owner || nextOwner->undefined ||
                                !nextOwner->cpuPatches.empty())
                                break;
                            ++run;
                        }
                        PendingIndexExpansion expansion{};
                        expansion.source = owner->texture;
                        expansion.destination = entry.indices;
                        expansion.width = key.width;
                        expansion.height = key.height;
                        const uint32_t x0 = col * extent.width;
                        const uint32_t x1 = std::min<uint32_t>(
                            (col + static_cast<uint32_t>(run)) * extent.width, key.width);
                        const uint32_t y0 = row * extent.height;
                        const uint32_t y1 =
                            std::min<uint32_t>((row + 1u) * extent.height, key.height);
                        expansion.region = {static_cast<int>(x0), static_cast<int>(y0),
                                            static_cast<int>(x1 - x0),
                                            static_cast<int>(y1 - y0)};
                        const uint32_t ownerScale =
                            std::min<uint32_t>(std::max(owner->scale, 1u), 0x1FFFu);
                        const uint32_t ownerFbw =
                            std::min<uint32_t>(std::max(owner->bufferWidth, 1u), 0x1FFFu);
                        expansion.pages = {
                            key.tbp0 >> 5u, pagesPerRow, owner->base >> 5u,
                            ownerFbw | (ownerScale << 16u) | 0x40000000u |
                                (key.psm == GS_PSM_T4 ? 0x20000000u : 0u)};
                        m_pendingIndexExpansions.push_back(expansion);
                        i += run;
                    }
                } else {
                    cpuPagesRel = relPages;
                }
                for (size_t i = 0u; i < cpuPagesRel.size();) {
                    const uint32_t rel = cpuPagesRel[i];
                    const uint32_t row = rel / pagesPerRow;
                    const uint32_t col = rel % pagesPerRow;
                    size_t run = 1u;
                    while (i + run < cpuPagesRel.size() &&
                           cpuPagesRel[i + run] == rel + run &&
                           cpuPagesRel[i + run] / pagesPerRow == row)
                        ++run;
                    const uint32_t x0 = col * extent.width;
                    const uint32_t x1 = std::min<uint32_t>(
                        (col + static_cast<uint32_t>(run)) * extent.width, key.width);
                    const uint32_t y0 = row * extent.height;
                    const uint32_t y1 = std::min<uint32_t>((row + 1u) * extent.height, key.height);
                    if (x0 < x1 && y0 < y1)
                        rects.push_back({x0, y0, x1, y1});
                    i += run;
                }
                for (uint32_t rel : cpuPagesRel)
                    resolvePages.set((basePage + rel) % kGsPageCount);
                markClutReads(key, resolvePages);
            } else {
                rects.push_back(entry.texelRegion);
            }
            const uint64_t t0 = prof ? nsNow() : 0u;
            if (canSplit) {
                if (resolvePages.any() && m_targets.ownsAny(resolvePages) &&
                    !m_targets.resolve(resolvePages, error))
                    return false;
            } else if (!resolveSource(key, entry.texelRegion, error)) {
                return false;
            }
            if (prof) prof->resolveNs += nsNow() - t0;
            const uint64_t t1 = prof ? nsNow() : 0u;
            uint64_t uploadedPixels = 0u;
            for (const GsRegion &rect : rects) {
                if (rect.empty())
                    continue;
                if (!uploadIndices(key, entry, rect, error))
                    return false;
                uploadedPixels += static_cast<uint64_t>(rect.width()) * rect.height();
            }
            if (prof) {
                prof->uploadIdxNs += nsNow() - t1;
                if (prof->texels >= uploadedPixels)
                    prof->texels -= uploadedPixels;
                prof->texels += uploadedPixels;
            }
        }
        if (!entry.paletteValid || entry.clutUploadPending) {
            const uint64_t tPal = prof ? nsNow() : 0u;
            buildPalette(key);
            std::array<uint32_t, 256> palette{};
            std::copy_n(m_clutRgba.begin(), std::min<size_t>(m_clutRgba.size(), palette.size()),
                        palette.begin());
            const uint64_t paletteHash = hashBytes(
                kHashSeed, reinterpret_cast<const uint8_t *>(palette.data()), sizeof(palette));
            if (!entry.paletteValid || entry.paletteHash != paletteHash) {
                if (!ensurePaletteTexture(entry, error))
                    return false;
                queuePaletteUpload(entry, palette.data());
                entry.paletteHash = paletteHash;
                entry.paletteValid = true;
                entry.needsExpand = true;
            }
            if (prof) prof->palNs += nsNow() - tPal;
        }
        // Ordinary indexed draws sample the R8 index image + palette directly
        // in the draw shader. Only a deferred entry that expands itself into
        // entry.texture at flush time still needs an expansion pass.
        if (entry.deferred) {
            PendingExpansion expansion;
            expansion.indices = entry.indices;
            expansion.palette = entry.paletteTexture;
            expansion.destination = entry.texture;
            expansion.width = key.width;
            expansion.height = key.height;
            expansion.region = {static_cast<int>(changed.x0), static_cast<int>(changed.y0),
                                static_cast<int>(changed.width()), static_cast<int>(changed.height())};
            m_pendingExpansions.push_back(expansion);
            m_stats.texelsUpdated += static_cast<uint64_t>(changed.width()) * changed.height();
        }
        entry.clutUploadPending = false;
        entry.texelDirty = false;
        entry.texelRegion.clear();
        entry.pendingTexelPages.reset();
        entry.identity.texels = 0u;
        entry.dirty.clear();
        ++m_stats.partialUpdates;
        reportProf();
        return true;
    }

    bool expanded = false;
    {
        const uint64_t t0 = prof ? nsNow() : 0u;
        if (!expandFromTarget(key, entry, region, expanded, error))
            return false;
        if (prof && expanded) {
            prof->expandNs += nsNow() - t0;
            ++prof->fromTarget;
        }
    }
    if (expanded) {
        entry.identity.texels = 0u;
        entry.clutUploadPending = false;
        entry.texelDirty = false;
        entry.texelRegion.clear();
        entry.pendingTexelPages.reset();
        entry.dirty.clear();
        ++m_stats.partialUpdates;
        m_stats.texelsUpdated += static_cast<uint64_t>(region.width()) * region.height();
        reportProf();
        return true;
    }

    {
        const uint64_t t0 = prof ? nsNow() : 0u;
        if (!resolveSource(key, region, error)) {
            return false;
        }
        if (prof) prof->resolveNs += nsNow() - t0;
    }

    const bool wholeTexture = region.x0 == 0u && region.y0 == 0u &&
                              region.x1 >= key.width && region.y1 >= key.height;
    const uint64_t tExpand = prof ? nsNow() : 0u;
    const uint64_t texelHash = expand(key, region);
    if (prof) prof->expandNs += nsNow() - tExpand;
    // TOL_TRACE_TEXUPD=1: the cache updates existing textures in place, so a single build-time dump
    // (TOL_GFX_DUMP_TEXTURES) only shows the first contents of a page. This reports whenever an update
    // makes a texture hold MORE visible texels than any earlier state - which is how the logo-card art
    // arriving into a reused VRAM page becomes visible in the log.
    if (traceTexUpd())
    {
        struct SeenState { uint32_t key; uint64_t best; };
        static SeenState sSeen[64] = {};
        static uint32_t sSeenCount = 0u;
        uint64_t nonBlack = 0u;
        for (uint32_t y = 0u; y < region.height(); ++y)
        {
            const uint8_t *row = m_staging.data() + static_cast<size_t>(y) * region.width() * 4u;
            for (uint32_t x = 0u; x < region.width(); ++x)
            {
                const uint8_t *p = row + static_cast<size_t>(x) * 4u;
                if (p[0] != 0u || p[1] != 0u || p[2] != 0u)
                    ++nonBlack;
            }
        }
        const uint64_t visible = nonBlack * static_cast<uint64_t>(key.width) * key.height /
                                 std::max<uint64_t>(1u, static_cast<uint64_t>(region.width()) * region.height());
        // `visible` expands from LOCAL MEMORY (m_vram), not from the GPU-side surface, so a low number cannot
        // distinguish "the art never reached VRAM" from "the palette/expansion is wrong". Count the raw bytes
        // in the page as well: if they are ~all zero, the page itself is empty and no amount of palette work
        // can help; if they are non-zero, the art is there and the expansion is what loses it.
        uint64_t pageNonZero = 0u, pageBytes = 0u;
        {
            const size_t pageBase = static_cast<size_t>(key.tbp0) * 256u;
            size_t pageSize = 0u;
            if (key.psm == GS_PSM_T4 || key.psm == GS_PSM_T4HL || key.psm == GS_PSM_T4HH)
                pageSize = static_cast<size_t>(key.width) * key.height / 2u;
            else if (key.psm == GS_PSM_T8 || key.psm == GS_PSM_T8H)
                pageSize = static_cast<size_t>(key.width) * key.height;
            else
                pageSize = static_cast<size_t>(key.width) * key.height * 4u;
            pageSize = std::min<size_t>(pageSize, 256u * 1024u);
            if (pageBase + pageSize <= m_vram.size()) {
                const uint8_t *page = m_vram.data() + pageBase;
                for (size_t i = 0u; i < pageSize; ++i)
                    if (page[i] != 0u)
                        ++pageNonZero;
                pageBytes = pageSize;
            }
        }
        const uint32_t probeKey = (key.tbp0 << 8u) ^ (key.psm << 4u) ^ (key.csa & 0xFu) ^ (key.cbp << 16u);
        SeenState *slot = nullptr;
        for (uint32_t i = 0u; i < sSeenCount; ++i)
            if (sSeen[i].key == probeKey) { slot = &sSeen[i]; break; }
        if (slot == nullptr && sSeenCount < 64u)
        {
            slot = &sSeen[sSeenCount++];
            slot->key = probeKey;
            slot->best = 0u;
        }
        if (slot != nullptr && visible > slot->best + 1000u)
        {
            slot->best = visible;
            static const auto sStart = std::chrono::steady_clock::now();
            const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - sStart).count();
            std::fprintf(stderr,
                         "[texupd] %.2fs frame=%u tbp0=%u psm=%u cbp=%u csa=%u %ux%u region=[%u,%u..%u,%u] "
                         "visible=%llu (total %llux%llu) localmem=%llu/%llu bytes\n",
                         now, tol::gfx::watch::frameNumber(), key.tbp0, key.psm, key.cbp, key.csa, key.width, key.height,
                         region.x0, region.y0, region.x1, region.y1,
                         static_cast<unsigned long long>(visible),
                         static_cast<unsigned long long>(key.width),
                         static_cast<unsigned long long>(key.height),
                         static_cast<unsigned long long>(pageNonZero),
                         static_cast<unsigned long long>(pageBytes));
        }
    }
    // A whole-texture re-expand whose raw texels hash to what we already hold,
    // with no palette change waiting, is the title screen re-uploading its own
    // UI: the GPU texture is already right, so skip the transfer entirely.
    const bool unchanged = wholeTexture && !entry.clutUploadPending &&
                           texelHash == entry.identity.texels;
    if (!unchanged) {
        const uint64_t t0 = prof ? nsNow() : 0u;
        if (!uploadRegion(entry.texture, region, error))
            return false;
        if (prof) prof->uploadNs += nsNow() - t0;
    }
    if (!unchanged && gpuPaletteEligible(key) && (entry.texelDirty || !entry.indicesValid)) {
        const uint64_t t0 = prof ? nsNow() : 0u;
        if (!uploadIndices(key, entry, region, error))
            return false;
        if (prof) prof->uploadIdxNs += nsNow() - t0;
    }

    // The stored hash described the whole texture before this patch. A whole-
    // texture expand re-derived it; a partial one would leave it wrong, and
    // rehashing would mean reading every texel, so the identity is cleared
    // rather than left wrong -- nothing should match a partially updated
    // texture against a replacement pack.
    if (wholeTexture) {
        entry.identity.texels = texelHash;
        entry.clutUploadPending = false;
    } else {
        entry.identity.texels = 0u;
    }
    entry.texelDirty = false;
    entry.texelRegion.clear();
    entry.pendingTexelPages.reset();
    entry.dirty.clear();
    ++m_stats.partialUpdates;
    m_stats.texelsUpdated += static_cast<uint64_t>(region.width()) * region.height();
    reportProf();
    return true;
}

bool GsTextureCache::build(const GsTextureKey &key, Entry &entry, std::string &error) {
    if (!m_device.valid()) {
        error = "SDL GPU device is not available";
        return false;
    }

    // A texture may be sourced from a region a render target still owns --
    // render-to-texture, which TOL uses. Resolving costs the extra detail a
    // scaled target holds; sampling the target directly is the fix, and is not
    // done yet.
    GsPageSet sourcePages;
    markSourcePages(key, sourcePages);
    if (m_targets.ownsAny(sourcePages))
        ++m_stats.renderTargetSources;

    bool expanded = false;
    if (!expandFromTarget(key, entry, {0u, 0u, key.width, key.height}, expanded, error))
        return false;
    if (expanded) {
        entry.identity = {};
        entry.identity.clut = hashClutWindow(key);
        ++m_stats.builds;
        return true;
    }

    if (!resolveSource(key, {0u, 0u, key.width, key.height}, error)) {
        return false;
    }

    const uint32_t width = key.width;
    const uint32_t height = key.height;
    m_staging.resize(static_cast<size_t>(width) * height * 4u);

    const bool indexed = gsIsIndexedPsm(key.psm);

    // Identity, computed off the same reads the expansion does. Dimensions and
    // format go into the texel hash because the same bytes read as 64x64 and as
    // 128x128 are different pictures.
    entry.identity = {};
    if (indexed) {
        // Only the palette window this texture can actually reach: CSA lets
        // many 4-bit textures share one CLUT, and folding in the whole thing
        // would make them all move together.
        entry.identity.clut = hashClutWindow(key);
    }

    entry.identity.texels = expand(key, {0u, 0u, width, height});
    dumpTexture(key, entry.identity, m_staging, m_stats.builds);

    SDL_GPUDevice *device = m_device.handle();
    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;
    const bool gpuPalette = gpuPaletteEligible(key);
    info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER |
                 (gpuPalette ? SDL_GPU_TEXTUREUSAGE_COLOR_TARGET : 0u);
    entry.texture = SDL_CreateGPUTexture(device, &info);
    if (!entry.texture) {
        error = std::string("SDL_CreateGPUTexture(texture cache): ") + SDL_GetError();
        return false;
    }
    entry.renderable = gpuPalette;

    SDL_GPUTransferBuffer *upload = takeUploadBuffer(m_staging.size());
    if (!upload) {
        error = std::string("SDL_CreateGPUTransferBuffer(texture cache): ") + SDL_GetError();
        SDL_ReleaseGPUTexture(device, entry.texture);
        entry.texture = nullptr;
        return false;
    }
    void *mapped = SDL_MapGPUTransferBuffer(device, upload, false);
    if (!mapped) {
        error = std::string("SDL_MapGPUTransferBuffer(texture cache): ") + SDL_GetError();
        SDL_ReleaseGPUTexture(device, entry.texture);
        entry.texture = nullptr;
        return false;
    }
    std::memcpy(mapped, m_staging.data(), m_staging.size());
    SDL_UnmapGPUTransferBuffer(device, upload);

    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(texture cache): ") + SDL_GetError();
        SDL_ReleaseGPUTexture(device, entry.texture);
        entry.texture = nullptr;
        return false;
    }
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        error = std::string("SDL_BeginGPUCopyPass(texture cache): ") + SDL_GetError();
        SDL_CancelGPUCommandBuffer(commands);
        SDL_ReleaseGPUTexture(device, entry.texture);
        entry.texture = nullptr;
        return false;
    }
    SDL_GPUTextureTransferInfo source{};
    source.transfer_buffer = upload;
    source.pixels_per_row = width;
    source.rows_per_layer = height;
    SDL_GPUTextureRegion region{};
    region.texture = entry.texture;
    region.w = width;
    region.h = height;
    region.d = 1u;
    SDL_UploadToGPUTexture(copy, &source, &region, false);
    SDL_EndGPUCopyPass(copy);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    if (fence != nullptr) {
        recycleUploadBuffer(upload, fence);
    }

    if (gpuPalette) {
        if (!uploadIndices(key, entry, {0u, 0u, width, height}, error)) {
            SDL_ReleaseGPUTexture(device, entry.texture);
            entry.texture = nullptr;
            if (entry.indices) {
                SDL_ReleaseGPUTexture(device, entry.indices);
                entry.indices = nullptr;
            }
            return false;
        }
        buildPalette(key);
        std::array<uint32_t, 256> palette{};
        std::copy_n(m_clutRgba.begin(), std::min<size_t>(m_clutRgba.size(), palette.size()),
                    palette.begin());
        if (!ensurePaletteTexture(entry, error)) {
            SDL_ReleaseGPUTexture(device, entry.texture);
            entry.texture = nullptr;
            SDL_ReleaseGPUTexture(device, entry.indices);
            entry.indices = nullptr;
            return false;
        }
        queuePaletteUpload(entry, palette.data());
        entry.paletteHash = hashBytes(
            kHashSeed, reinterpret_cast<const uint8_t *>(palette.data()), sizeof(palette));
        entry.paletteValid = true;
    }

    ++m_stats.builds;
    m_stats.texelsExpanded += static_cast<uint64_t>(width) * height;
    return true;
}

} // namespace tol::gfx
