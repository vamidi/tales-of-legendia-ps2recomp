// Texture cache: GS texture regions expanded to RGBA8 GPU textures.
//
// Everything the GS can put in front of the texture unit ends up as one
// R8G8B8A8 texture here -- indexed formats resolved through their CLUT, 16-bit
// formats expanded, TEXA applied. The fragment shader then only has to deal
// with wrapping and filtering, not with PSM variety.
//
// Entries are keyed on everything that changes the texels, and invalidated by
// local-memory page, so transfers refresh only affected texels on next use.
#pragma once

#include "gfx/backends/sdlgpu/sdlgpu_targets.h"
#include "gfx/gs/gs_vram.h"

#include "runtime/gs/gs_types.h"

#include <SDL3/SDL_gpu.h>

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace tol::gfx {

class SdlGpuDevice;
class GsTargetCache;

struct GsTextureKey {
    uint32_t tbp0 = 0u;
    uint32_t tbw = 1u;
    uint32_t psm = 0u;
    uint32_t width = 1u;
    uint32_t height = 1u;
    uint32_t cbp = 0u;
    uint32_t cpsm = 0u;
    uint32_t csm = 0u;
    uint32_t csa = 0u;
    // TA0 | AEM << 8 | TA1 << 16: part of the key because TEXA decides the
    // alpha of every texel in a 16- or 24-bit format.
    uint32_t texa = 0u;
    // CBW | COU << 8 | COV << 16, which addresses a CSM2 palette.
    uint32_t texclut = 0u;

    bool operator==(const GsTextureKey &other) const = default;
};

struct GsTextureKeyHash {
    size_t operator()(const GsTextureKey &key) const;
};

// Content identity independent of the cache address. Separate texel and CLUT
// hashes let replacements match base art across palette animation.
struct GsTextureIdentity {
    uint64_t texels = 0u;
    uint64_t clut = 0u;  // zero when the format is not indexed

    bool operator==(const GsTextureIdentity &other) const = default;
};

// What a deferred indexed-from-target draw needs recorded at flush time: the
// expansion destination (also the texture the draw samples), its palette, the
// CT32 target the indices' bytes come from, and the shader's page mapping.
struct DeferredIndex8Info {
    SDL_GPUTexture *texture = nullptr;
    SDL_GPUTexture *palette = nullptr;
    GsSurface *source = nullptr;
    std::array<uint32_t, 4> pages{};
    uint32_t width = 0u;
    uint32_t height = 0u;
    GsTextureKey key{};
};

enum class DeferredIndex8Status { Ineligible, Ready, PaletteFlush };

// Direct palette sampling: a large indexed texture kept as R8 indices and
// looked up in the bound palette by the draw shader, avoiding a full RGBA
// re-expansion whenever the CLUT changes.
struct DirectIndexedTexture {
    SDL_GPUTexture *indices = nullptr;
    SDL_GPUTexture *palette = nullptr;
};

struct GsTextureCacheStats {
    uint64_t lookups = 0u;
    uint64_t hits = 0u;
    uint64_t builds = 0u;
    uint64_t invalidations = 0u;
    uint64_t invalidationsFromHostWrite = 0u;
    uint64_t invalidationsFromDraw = 0u;
    // Entries kept and patched in place rather than discarded, and the texels
    // that cost. The difference between this and texelsExpanded is the whole
    // point: a movie writing tiles into a texture should not re-expand the
    // texture.
    uint64_t partialUpdates = 0u;
    uint64_t texelsUpdated = 0u;
    uint64_t evictions = 0u;
    uint64_t texelsExpanded = 0u;
    // Textures sourced from a region a render target owns. Correct, but the
    // resolve costs the extra detail a scaled target holds.
    uint64_t renderTargetSources = 0u;
    // Of those, 8-bit indexed ones built on the GPU from the target itself.
    uint64_t expandedFromTargets = 0u;

    double hitRate() const {
        return lookups == 0u ? 0.0
                             : static_cast<double>(hits) / static_cast<double>(lookups);
    }
};

class GsTextureCache {
public:
    GsTextureCache(SdlGpuDevice &device, GsVram &vram, GsTargetCache &targets);
    void setExternalCommands(std::function<SDL_GPUCommandBuffer *()> provider) { m_externalCommands = std::move(provider); }

    ~GsTextureCache();

    GsTextureCache(const GsTextureCache &) = delete;
    GsTextureCache &operator=(const GsTextureCache &) = delete;

    void reset();

    // Returns the GPU texture for this draw state's TEX0/TEXA/TEXCLUT, building
    // it from local memory on a miss. Null on failure, with `error` filled.
    // When the entry is a large indexed texture, `direct` receives its R8
    // index image and palette for shader-side palette lookup.
    SDL_GPUTexture *acquire(const GSDrawState &state, std::string &error,
                            DirectIndexedTexture *direct = nullptr);

    // Why a range of local memory stopped being trustworthy. Kept apart
    // because the two have very different fixes: a host write really did
    // change the texels, whereas a draw only wrote pixels that may share pages
    // with a texture and often leaves its content identical.
    enum class InvalidationSource { HostWrite, Draw };

    // Marks entries stale; repeated tile writes coalesce until the next acquire.
    void invalidate(const GsPageSet &pages, InvalidationSource source);
    // Draw-time invalidation split by entry kind: deferred entries expand at
    // flush time in batch order, while ordinary cached textures only need the
    // flush-wide union once at the end.
    void invalidateDeferredDraw(const GsPageSet &pages);
    void invalidateCachedDraw(const GsPageSet &pages);

    // Records a complete small palette-format image upload (16 or 256 entries,
    // CT32/CT16) in linear entry order. The GS keeps a CLUT cache keyed by
    // TEX0/CBP; T4 texture uploads can overlap the palette VRAM area without
    // making the already-loaded palette disappear, so keep the last uploaded
    // palette as a fallback when the VRAM bytes read as all zero.
    void noteImageUpload(const GSTransferCommand &command, const uint8_t *data, uint32_t sizeBytes);

    const GsTextureCacheStats &stats() const { return m_stats; }
    void resetStats() { m_stats = {}; }
    size_t size() const { return m_entries.size(); }

    // True when the next miss would clear the cache. Callers holding texture
    // pointers -- a queued draw does -- must retire them before that happens.
    bool evictionImminent() const;

    // Pages a draw state's texture would be built from, so a caller can tell
    // whether queued work still owes it content.
    GsPageSet sourcePagesFor(const GSDrawState &state) const;
    // The CLUT pages an indexed draw state reads.
    GsPageSet clutPagesFor(const GSDrawState &state) const;

    // Texture patches are staged on the CPU and uploaded in one command buffer
    // before the next draw flush, instead of one submit per patch.
    bool hasPendingUploads() const { return !m_pendingUploads.empty(); }
    bool flushPendingUploads(std::string &error);
    // Records the staged patches into an already-acquired command buffer so
    // they ride the next draw flush instead of each submitting their own.
    bool recordPendingUploads(SDL_GPUCommandBuffer *commands, std::string &error);
    // GPU palette expansions staged until the next flush so each patch does
    // not submit its own command buffer.
    bool hasPendingExpansions() const { return !m_pendingExpansions.empty(); }
    bool flushPendingExpansions(std::string &error);
    bool recordPendingExpansions(SDL_GPUCommandBuffer *commands, std::string &error);
    // Raw-index GPU updates for target-owned pages of large indexed textures.
    bool hasPendingIndexExpansions() const { return !m_pendingIndexExpansions.empty(); }
    bool flushPendingIndexExpansions(std::string &error);
    bool recordPendingIndexExpansions(SDL_GPUCommandBuffer *commands, std::string &error);

    // True when a queued draw writes the exact VRAM blocks this draw's texture
    // will read. 256-byte blocks are the unit because both the pending target
    // (CT32) and the CLUT rect can map to the same physical blocks while their
    // pages overlap at coarse granularity.
    bool sourceTouchesPending(const GSDrawState &state, const GsPageSet &pendingPages,
                              const uint64_t *pendingBlockBits, bool precise) const;

    // True when the cached texture behind `texture` reads any of `pages`.
    bool textureTouchesPages(SDL_GPUTexture *texture, const GsPageSet &pages) const;

    // An 8-bit indexed draw whose texel bytes a native CT32 render target
    // holds, and whose palette is CPU-sourced (not owned or pending). The
    // caller queues the draw and lets the flush expand the texture from the
    // target in draw order, instead of flushing and submitting per draw.
    // `PaletteFlush` means a palette upload is already pending in the open
    // draw queue, so the caller must flush before committing the new palette.
    DeferredIndex8Status tryDeferredIndex8(const GSDrawState &state, const GsPageSet &pendingPages,
                                           bool allowPaletteUpdate, DeferredIndex8Info &out,
                                           std::string &error);
    // Whether a deferred indexed-from-target entry must expand before the next
    // draw: true after its source page was written or its palette changed.
    bool deferredNeedsExpand(const GsTextureKey &key) const;
    void markDeferredExpanded(const GsTextureKey &key);
    // A deferred indexed draw sampled the live target directly; its source
    // dirtiness is consumed without expanding the fallback RGBA texture.
    void markDeferredSampled(const GsTextureKey &key);

private:
    struct Entry {
        SDL_GPUTexture *texture = nullptr;
        // Texture pages and palette pages together, for callers that ask
        // "which pages does this entry read".
        GsPageSet pages;
        // The same two kept apart, because what a write to each one means is
        // different: a texel write changes what the texture shows, a palette
        // write only might. regionForPages maps texel pages; it has no answer
        // for a palette page, and treating "no answer" as "untrustworthy" was
        // dropping textures on every palette rewrite.
        GsPageSet texelPages;
        GsPageSet clutPages;
        GsTextureIdentity identity;
        // Texels a host write has invalidated but which have not been
        // re-expanded yet. Empty means the texture is current.
        GsRegion dirty;
        GsPageSet dirtyPages;
        // A palette page was written. On next use the palette window is
        // re-hashed; when it is unchanged -- the common case, a game
        // re-uploading the same CLUT every frame -- nothing else happens.
        bool clutDirty = false;
        // Set when a refresh saw the palette actually change and cleared by
        // the next whole-texture upload. The texel hash cannot see a palette
        // change (it hashes indices), so this is what stops an unchanged-
        // indices texture from skipping an upload it needs.
        bool clutUploadPending = false;
        // Created as a colour target too, so it can be built on the GPU.
        bool renderable = false;
        // Palette for indexed expansion and deferred from-target draws (256x1 RGBA8).
        SDL_GPUTexture *paletteTexture = nullptr;
        uint64_t paletteHash = 0u;
        bool paletteValid = false;
        // The expanded texture is stale until the flush records a new expansion
        // pass (source page written or palette changed).
        bool needsExpand = true;
        bool deferred = false;
        // Cached indexed-from-target source view and CLUT-page state. The
        // source view is fixed once it covers the texel pages; page ownership
        // is synced at flush time, so it does not have to be re-searched for
        // every sprite in the storm's page-cycling loop.
        GsSurface *deferredTarget = nullptr;
        GsPageSet deferredClutPages;
        bool deferredClutClean = false;
        bool deferredTargetValid = false;
        // Large indexed textures keep their indices in an R8 image so a CLUT
        // rewrite re-expands them on the GPU instead of re-reading and
        // remapping a million texels on the CPU every frame.
        SDL_GPUTexture *indices = nullptr;
        bool indicesValid = false;
        // Texel region invalidated since the last update (kept apart from the
        // whole-texture merge a palette change does) so the index cache can be
        // patched before a GPU re-expansion.
        GsRegion texelRegion;
        bool texelDirty = false;
        // Exact pages invalidated since the last update, so the index cache
        // can be patched in tight page-row runs instead of a bounding box.
        GsPageSet pendingTexelPages;
        // The R8 index image was created with colour-target usage, so
        // target-owned pages can be expanded into it on the GPU.
        bool indicesRenderable = false;
    };

    struct PaletteUpload {
        uint32_t dbp = 0u;
        uint32_t dpsm = 0u;
        uint32_t count = 0u;
        uint32_t entries[256] = {};
    };
    PaletteUpload m_paletteUploads[32];
    uint32_t m_paletteUploadCount = 0u;

    bool build(const GsTextureKey &key, Entry &entry, std::string &error);
    bool resolveSource(const GsTextureKey &key, const GsRegion &region, std::string &error);
    // Pages a palette read needs current in local memory.
    void markClutReads(const GsTextureKey &key, GsPageSet &pages) const;
    // An 8-bit indexed texture whose texels a native CT32 target holds is
    // built on the GPU from that target rather than read back; `handled`
    // stays false when the texture is not one of those.
    bool expandFromTarget(const GsTextureKey &key, Entry &entry, GsRegion region, bool &handled,
                          std::string &error);
    // Fills m_clutRgba with the texture's palette as final RGBA.
    void buildPalette(const GsTextureKey &key);
    void checkAgainstCpu(const GsTextureKey &key, Entry &entry, const GsRegion &region);
    // Re-expands and re-uploads only `entry.dirty`.
    bool update(const GsTextureKey &key, Entry &entry, std::string &error);
    // Re-hashes the palette window after a write to a palette page, and
    // schedules a whole-texture re-expand when it really changed.
    void refreshClut(const GsTextureKey &key, Entry &entry);
    // Hash of the palette window this texture's indices resolve into.
    uint64_t hashClutWindow(const GsTextureKey &key) const;
    // Fills m_staging with RGBA8 for one texel rectangle. Returns the hash of
    // the raw texels it read, which is the whole texture's identity only when
    // the region is the whole texture.
    uint64_t expand(const GsTextureKey &key, const GsRegion &region);
    bool uploadRegion(SDL_GPUTexture *texture, const GsRegion &region, std::string &error);
    // Large indexed textures only: index image maintenance and GPU palette
    // expansion.
    static bool gpuPaletteEligible(const GsTextureKey &key);
    bool ensurePaletteTexture(Entry &entry, std::string &error);
    void queuePaletteUpload(Entry &entry, const uint32_t *palette);
    bool uploadIndices(const GsTextureKey &key, Entry &entry, const GsRegion &region,
                       std::string &error);
    struct PendingUpload
    {
        SDL_GPUTexture *texture = nullptr;
        GsRegion region{};
        std::vector<uint8_t> pixels;
    };
    std::vector<PendingUpload> m_pendingUploads;
    struct PendingExpansion
    {
        SDL_GPUTexture *indices = nullptr;
        SDL_GPUTexture *palette = nullptr;
        SDL_GPUTexture *destination = nullptr;
        uint32_t width = 0u;
        uint32_t height = 0u;
        SDL_Rect region{};
    };
    std::vector<PendingExpansion> m_pendingExpansions;
    struct PendingIndexExpansion {
        SDL_GPUTexture *source = nullptr;
        SDL_GPUTexture *destination = nullptr;
        uint32_t width = 0u;
        uint32_t height = 0u;
        SDL_Rect region{};
        std::array<uint32_t, 4> pages{};
    };
    std::vector<PendingIndexExpansion> m_pendingIndexExpansions;
    SDL_GPUTransferBuffer *m_uploadBatch = nullptr;
    uint32_t m_uploadBatchCapacity = 0u;
    // Transfer buffers come from a fence-guarded pool: the movie path uploads
    // dozens of regions a frame, and creating a fresh buffer per region spent
    // a quarter of the EE thread inside the driver's allocator.
    SDL_GPUTransferBuffer *takeUploadBuffer(size_t bytes);
    void recycleUploadBuffer(SDL_GPUTransferBuffer *buffer, SDL_GPUFence *fence);
    void releaseUploadPool();
    void indexEntry(Entry &entry);
    void markSourcePages(const GsTextureKey &key, GsPageSet &pages) const;
    void markTexelPages(const GsTextureKey &key, GsPageSet &pages) const;
    void markClutPages(const GsTextureKey &key, GsPageSet &pages) const;
    // Which texels of a texture a set of local-memory pages covers.
    GsRegion regionForPages(const GsTextureKey &key, const GsPageSet &pages) const;
    static GsTextureKey keyFor(const GSDrawState &state);

    SdlGpuDevice &m_device;
    std::function<SDL_GPUCommandBuffer *()> m_externalCommands;
    GsVram &m_vram;
    GsTargetCache &m_targets;
    std::unordered_map<GsTextureKey, Entry, GsTextureKeyHash> m_entries;
    std::vector<Entry *> m_deferredEntries;
    // Reverse index so a write or draw only touches entries whose texel or
    // CLUT pages it wrote, instead of scanning every cached texture.
    std::array<std::vector<Entry *>, kGsPageCount> m_texelByPage;
    std::array<std::vector<Entry *>, kGsPageCount> m_clutByPage;
    // The same index restricted to deferred entries (draw-time ordered
    // invalidation).
    std::array<std::vector<Entry *>, kGsPageCount> m_deferredTexelByPage;
    std::array<std::vector<Entry *>, kGsPageCount> m_deferredClutByPage;
    // sourcePagesFor's last answer: consecutive draws nearly always share a
    // texture, and the page walk runs twice for each of them.
    mutable GsTextureKey m_lastSourceKey{};
    mutable GsPageSet m_lastSourcePages{};
    mutable bool m_lastSourceValid = false;
    // Deferred indexed-from-target lookups: consecutive tiles repeat the same
    // key, so the target owner and CLUT page set are resolved once per run.
    mutable GsTextureKey m_lastDeferredKey{};
    mutable bool m_lastDeferredValid = false;
    mutable GsSurface *m_lastDeferredTarget = nullptr;
    static constexpr size_t kKeyCacheSlots = 64u;
    struct KeyCacheSlot {
        GsTextureKey key{};
        Entry *entry = nullptr;
    };
    std::array<KeyCacheSlot, kKeyCacheSlots> m_keyCache{};
    mutable GsPageSet m_lastDeferredClutPages{};
    mutable bool m_lastDeferredClutClean = false;
    std::vector<uint8_t> m_staging;
    // Expand scratch: raw texels for one row (indices for indexed PSMs, whole
    // words when the indices ride inside a 32-bit layout), and the palette
    // resolved to final RGBA so the texel loop is one lookup per pixel.
    std::vector<uint8_t> m_rawRow;
    std::vector<uint8_t> m_idxRow;
    std::vector<uint32_t> m_clutRgba;

    struct UploadBuffer {
        SDL_GPUTransferBuffer *buffer = nullptr;
        // Non-null while a submitted command buffer may still read the buffer.
        SDL_GPUFence *fence = nullptr;
        size_t bytes = 0u;
    };
    std::vector<UploadBuffer> m_uploadPool;
    GsTextureCacheStats m_stats{};
};

} // namespace tol::gfx
