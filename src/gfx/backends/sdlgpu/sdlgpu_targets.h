// Render-target cache: GS framebuffer and Z-buffer regions held as GPU
// textures at the configured resolution scale.
//
// This is the difference between this backend and the compute rasteriser it
// replaces. Nothing draws into swizzled local memory, so a target can be any
// multiple of its GS size; local memory is the backing store, synchronised at
// the boundaries where something outside the GPU can observe it.
//
// GPU page ownership and exact CPU patches can coexist within one surface:
//
//   drawing        -> the texture is ahead of local memory   (gpuDirty)
//   host writes    -> exact native CT32 patches, or a resolved upload region
//   resolve()      -> texture back into local memory
//   refresh()      -> local memory back into the texture
#pragma once

#include "gfx/gs/gs_vram.h"

#include "runtime/gs/gs_types.h"

#include <SDL3/SDL_gpu.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace tol::gfx {

class SdlGpuDevice;

// A half-open region of a surface, in GS pixels. Ownership is tracked per
// region rather than per surface: a game that redraws a status bar should not
// cost a 512x448 readback, and one that transfers a movie frame into part of a
// buffer should not invalidate the rest of it.
struct GsRegion {
    uint32_t x0 = 0u;
    uint32_t y0 = 0u;
    uint32_t x1 = 0u;  // exclusive
    uint32_t y1 = 0u;  // exclusive

    bool empty() const { return x1 <= x0 || y1 <= y0; }
    uint32_t width() const { return empty() ? 0u : x1 - x0; }
    uint32_t height() const { return empty() ? 0u : y1 - y0; }

    void clear() { x0 = y0 = x1 = y1 = 0u; }

    void merge(const GsRegion &other) {
        if (other.empty())
            return;
        if (empty()) {
            *this = other;
            return;
        }
        x0 = std::min(x0, other.x0);
        y0 = std::min(y0, other.y0);
        x1 = std::max(x1, other.x1);
        y1 = std::max(y1, other.y1);
    }

    bool intersects(const GsRegion &other) const {
        return !empty() && !other.empty() && x0 < other.x1 && other.x0 < x1 &&
               y0 < other.y1 && other.y0 < y1;
    }

    bool contains(const GsRegion &other) const {
        return other.empty() ||
               (!empty() && x0 <= other.x0 && y0 <= other.y0 && x1 >= other.x1 &&
                y1 >= other.y1);
    }
};

struct GsSurface {
    // Identity, as the FRAME or ZBUF register names it.
    uint32_t base = 0u;         // 256-byte block address (fbp << 5)
    uint32_t bufferWidth = 1u;  // FBW, in units of 64 pixels
    uint32_t psm = 0u;
    bool depth = false;

    // Extent in GS pixels; the texture is this multiplied by `scale`.
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t scale = 1u;

    SDL_GPUTexture *texture = nullptr;

    // Bounds of GPU writes; only ownedPages within these bounds may resolve.
    GsRegion gpuDirty;
    // Where local memory holds pixels the texture does not.
    GsRegion needsUpload;
    // Cell-precise companion for page-tiled CT32 views: the exact physical
    // pages whose cells still need a VRAM upload. Valid only once the initial
    // whole-surface upload has been consumed; refresh/import use it instead of
    // expanding the bounding box over disjoint wrapped cells.
    GsPageSet uploadPages;
    bool uploadPagesValid = false;

    // Geometry derived from the view identity, cached because markDrawn
    // visits every alias surface for every batch.
    struct PageGeometry {
        GsPageExtent extent{};
        uint32_t pagesPerRow = 1u;
        uint32_t pageRows = 0u;
        uint32_t pageCells = 0u;
        uint32_t basePage = 0u;
        bool cellMapped = false;
        bool pageUpload = false;
    };
    PageGeometry geometry;

    bool computePageUploadCapable() const {
        if (depth || psm != GS_PSM_CT32 || scale != 1u || (base & 31u) != 0u ||
            width != bufferWidth * 64u || height == 0u || (height % 32u) != 0u)
            return false;
        return pages.count() == static_cast<size_t>(bufferWidth) * (height / 32u);
    }
    void refreshGeometry() {
        geometry.extent = gsPageExtent(psm);
        geometry.basePage = (base >> 5u) % kGsPageCount;
        if (base & 31u) {
            geometry.cellMapped = false;
            geometry.pageUpload = computePageUploadCapable();
            return;
        }
        if (!geometry.extent.valid()) {
            geometry.cellMapped = false;
            geometry.pageUpload = computePageUploadCapable();
            return;
        }
        geometry.pagesPerRow = std::max<uint32_t>(
            std::max<uint32_t>(bufferWidth, 1u) * 64u / geometry.extent.width, 1u);
        geometry.pageRows = (height + geometry.extent.height - 1u) / geometry.extent.height;
        geometry.pageCells = geometry.pageRows * geometry.pagesPerRow;
        geometry.cellMapped = geometry.pageCells <= kGsPageCount;
        geometry.pageUpload = computePageUploadCapable();
    }
    bool pageUploadCapable() const { return geometry.pageUpload; }

    void clearNeedsUpload() {
        needsUpload.clear();
        uploadPages.reset();
        uploadPagesValid = pageUploadCapable();
    }

    void setNeedsUploadWhole() {
        needsUpload = depth ? GsRegion{} : wholeRegion();
        uploadPages.reset();
        uploadPagesValid = false;
    }
    // Exact CPU writes may coexist with GPU-owned neighbours in the same page.
    std::vector<GsRegion> cpuPatches;
    // Nothing has been drawn or uploaded yet, so a load can be discarded.
    bool undefined = true;

    GsPageSet pages;
    // Allocated pages can overlap; only this subset may write back to VRAM.
    GsPageSet ownedPages;
    // Scratch stamp used by markDrawn() to visit each alias once.
    uint32_t markStamp = 0u;
    // Last write generation this surface's GPU page content reflects.
    // Aliasing views compare versions so switching between them only copies
    // the pages the other view actually changed since they last agreed.
    std::array<uint64_t, kGsPageCount> pageVersion{};
    // Destination-alpha-test snapshot of this surface (a separate sampler
    // texture) and the pixels written since it last matched the surface.
    SDL_GPUTexture *dateSnapshot = nullptr;
    // Dirty cells of the DATE snapshot, in 64x32 GS-pixel cells (same grid as
    // the page cells of a native CT32 view). Cleared per copied rectangle.
    GsPageSet dateSnapshotDirtyCells;
    bool dateSnapshotDirtyAll = false;
    bool dateSnapshotValid = false;

    bool ownsAnything() const { return !gpuDirty.empty(); }
    GsRegion wholeRegion() const { return {0u, 0u, width, height}; }
};

struct GsTargetCacheStats {
    uint64_t surfacesCreated = 0u;
    uint64_t colorResolves = 0u;
    uint64_t colorRefreshes = 0u;
    uint64_t depthDiscards = 0u;
    uint64_t resolvedPixels = 0u;
    uint64_t refreshedPixels = 0u;
    uint64_t pendingCopyCalls = 0u;
    uint64_t pendingCopyPixels = 0u;
    uint64_t cpuPatchCalls = 0u;
    uint64_t cpuPatchPixels = 0u;
    uint64_t cpuPatchNanos = 0u;
    uint64_t importCalls = 0u;
    uint64_t importPatchPixels = 0u;
    uint64_t importNonPrecise = 0u;
    uint64_t refreshPatchPixels = 0u;
    uint64_t importNanos = 0u;
    uint64_t resolveNanos = 0u;
    uint64_t hostWriteResolves = 0u;
    uint64_t hostWriteResolvePixels = 0u;
    uint64_t partialResolves = 0u;
    uint64_t partialResolvePixels = 0u;
    uint64_t fullResolves = 0u;
};

class GsTargetCache {
public:
    GsTargetCache(SdlGpuDevice &device, GsVram &vram);
    ~GsTargetCache();

    GsTargetCache(const GsTargetCache &) = delete;
    GsTargetCache &operator=(const GsTargetCache &) = delete;

    void setGpuSyncHook(std::function<bool()> hook) { m_gpuSync = std::move(hook); }
        void setScale(uint32_t scale);
    uint32_t scale() const { return m_scale; }

    void reset();

    // Finds or creates the surface for a FRAME/ZBUF region, growing it to at
    // least the requested extent. Returns null only on a device failure.
    GsSurface *acquire(uint32_t base,
                       uint32_t bufferWidth,
                       uint32_t psm,
                       bool depth,
                       uint32_t minWidth,
                       uint32_t minHeight,
                       std::string &error);

    // Makes local memory current for every surface overlapping `pages`.
    bool resolve(const GsPageSet &pages, std::string &error);
    // Before a host write to `pages`: brings back what the GPU owns there
    // and the write will not replace. `covered` are pages it writes whole.
    bool resolveForHostWrite(const GsPageSet &pages, std::string &error,
                             const GsPageSet &covered = {});
    bool resolveAll(std::string &error);

    // Records that local memory changed under `pages`.
    void invalidate(const GsPageSet &pages, bool preserveOwned = false);

    // True when a colour draw writing `pages` aliases a depth surface's
    // storage. The two are separate GPU textures, so the caller must flush
    // first and then retire the depth surface: on the GS the colour write
    // overwrites the Z bytes in place.
    bool touchesDepth(const GsPageSet &pages) const;
    bool hasDepth() const { return m_hasDepth; }
    void invalidateDepthAliases(const GsPageSet &pages);

    // CT32 uploads can patch resident native targets across pitch changes.
    bool canPatchHostWrite(const GsPageSet &pages) const;
    // The one surface holding GPU-drawn content in these pages, when it is
    // native CT32 and covers all of them; null otherwise. After refresh() its
    // texture is the current content of every one of those pages.
    // `allowScaled`: also an upscaled owner, for readers that sample it at
    // each GS pixel's sample point.
    GsSurface *nativeOwner(const GsPageSet &pages, bool allowScaled = false);
    // The newest native CT32 view owning `page`'s GPU content, or null.
    GsSurface *pageOwner(uint32_t page) const;
    // Pages a host write fully overwrote no longer need a GPU readback: the
    // CPU bytes are authoritative and the surface's CPU patches carry them.
    void releaseOwnedPages(const GsPageSet &pages);
    // A native CT32 view whose pages cover `pages`, whether or not it owns
    // them; shared page sync makes its texture current before it is sampled.
    GsSurface *samplingView(const GsPageSet &pages) const;
    void patchHostWrite(const GsPageSet &pages, const GsPageSet &covered, uint32_t base,
                        uint32_t bw, uint32_t x, uint32_t y, uint32_t width,
                        uint32_t firstPixel, uint32_t endPixel);
    // Add only pages whose requested CT32 words are not already CPU-current.
    void markReadPagesCt32(GsPageSet &pages, uint32_t base, uint32_t bw,
                           const GsRegion &region) const;

    // True when a colour surface holds pixels for `pages` that local memory
    // does not, i.e. reading those pages would need a resolve first.
    bool ownsAny(const GsPageSet &pages) const;

    // Brings a surface's texture up to date with local memory if needed.
    bool refresh(GsSurface &surface, std::string &error, SDL_GPUCommandBuffer *commands = nullptr);

    // Page imports between alias views are recorded and submitted with the
    // next draw flush instead of one command buffer per import.
    bool hasPendingCopies() const { return !m_pendingCopies.empty() || !m_pendingPatches.empty(); }
    bool recordPendingCopies(SDL_GPUCommandBuffer *commands, std::string &error);
    bool flushPendingCopies(std::string &error);
    bool pendingCopiesTouch(const GsPageSet &pages) const;

    // Copy native CT32 pages across pitches, reinterpret matching CT32/CT16
    // views, or resolve unsupported aliases before this view uses them.
    bool prepareColorView(GsSurface &surface, std::string &error);

    // The GPU-only subset of prepareColorView() used when a draw queue stays
    // open across an alias switch: no local-memory uploads or readbacks, just
    // page copies recorded between batches in the same command buffer.
    // canDeferColorPrepare() reports whether that path applies.
    bool canDeferColorPrepare(const GsSurface &surface) const;
    bool prepareColorViewDeferred(GsSurface &surface, std::string &error,
                                  SDL_GPUCommandBuffer *commands = nullptr);
    // Shared page ownership for native CT32 views: a draw syncs only the VRAM
    // pages it writes (and a sampler only the pages it reads) from whichever
    // view currently owns them, instead of importing a whole view on switch.
    bool lazyPageSyncCapable(const GsSurface &surface) const;
    bool needsPageSync(const GsSurface &surface, const GsPageSet &pages) const;
    bool syncSurfacePages(GsSurface &surface, const GsPageSet &pages,
                          std::string &error, SDL_GPUCommandBuffer *commands,
                          bool recordCopies = true);
    // While a draw chunk records into `commands`, CPU patches upload through
    // a shared mapped arena in that same command buffer instead of acquiring
    // and submitting one command buffer per patch.
    void beginPatchRecording(SDL_GPUCommandBuffer *commands) { m_patchCommands = commands; }
    void endPatchRecording();

    // Records that a draw wrote this region of a surface.
    void markDrawn(GsSurface &surface, const GsRegion &region,
                   const GsPageSet *exactPages = nullptr);
    // A full-surface overwrite with a constant (a clear): detach the pages from
    // any other aliasing owners without importing their old contents, then take
    // ownership of every page with a fresh page version.
    void overwriteAll(GsSurface &surface);

    // The region of a surface the given pages cover, clipped to it.
    GsRegion regionForPages(const GsSurface &surface, const GsPageSet &pages) const;

    // The colour surface currently holding a display buffer, or null. Lets
    // presentation composite from the scaled texture instead of forcing a
    // resolve down to native resolution.
    GsSurface *findColorSurface(uint32_t base, uint32_t psm, uint32_t bufferWidth = 0u) const;

    // Any colour surface living in this page, regardless of PSM, geometry or buffer width.
    //
    // The display circuit's PSM comes from DISPFB2, while the page can have been written in a different
    // colour format: this guest draws its frame into page 224 and then copies it into page 0 with sprite
    // strips, and DISPFB2 decodes as CT32 whatever the strips were drawn as. A psm-sensitive lookup then
    // found nothing at page 0, the presenter concluded the display page had never been drawn, and it went
    // hunting through the frame contexts - picking up texture pages (measured: fbp 356..364, fbw 2) and
    // presenting those instead. This lookup answers "has this page been written at all", which is the
    // question that decision actually needs.
    GsSurface *findColorSurfaceAtBase(uint32_t base) const;

    // A colour surface that can stand in for a texture read of this region --
    // same base, format and buffer width, and already holding drawn content.
    // Sampling it directly avoids resolving it to local memory and rebuilding
    // a native-resolution copy, and keeps the detail a scaled target holds.
    // Not const: a surface whose local memory moved on underneath is brought up
    // to date here rather than being rejected, since a partial upload beats
    // resolving it and rebuilding a texture from the result.
    GsSurface *findSampleSource(uint32_t base, uint32_t psm, uint32_t bufferWidth);

    // The first surface findSampleSource would consider, without bringing it
    // up to date. With no CPU patches or pending upload, it is what that
    // returns, and finding it changed nothing.
    GsSurface *sampleCandidate(uint32_t base, uint32_t psm, uint32_t bufferWidth) const;

    // Reads a colour surface back at its full scaled resolution, as RGBA8 rows
    // of width*scale pixels. Used by presentation, which wants the scaled
    // image rather than the native-resolution one resolve() produces.
    bool download(GsSurface &surface, std::vector<uint8_t> &out, std::string &error);

    const GsTargetCacheStats &stats() const { return m_stats; }
    GsTargetCacheStats &mutableStats() { return m_stats; }
    void resetStats() { m_stats = {}; }

    // Bumped whenever a surface's ownership, dirty state or geometry changes.
    // Callers that cache "this view needs no import" compare it to skip
    // re-walking the surface list on every primitive.
    void resetPatchArena() { m_patchArenaUsed = 0u; }
        uint64_t mutationEpoch() const { return m_mutationEpoch; }

    // Uploads CPU host writes queued into the shared patch arena when no
    // command buffer was open (for example while building a texture).
    bool recordPendingPatches(SDL_GPUCommandBuffer *commands, std::string &error);

private:
    struct PendingPatchUpload {
        GsSurface *surface = nullptr;
        SDL_GPUTexture *texture = nullptr;
        uint32_t scale = 1u;
        uint32_t arenaOffset = 0u;
        std::vector<GsRegion> regions;
    };
    bool resolveSurfaces(const std::vector<GsSurface *> &surfaces, std::string &error);
    bool applyCpuPatches(GsSurface &surface, std::string &error,
                         SDL_GPUCommandBuffer *commands = nullptr, bool allowQueue = false);
    bool importColorPages(GsSurface &surface, const std::vector<GsSurface *> &sources,
                           std::string &error, SDL_GPUCommandBuffer *commands = nullptr);
    bool resolveSurface(GsSurface &surface, std::string &error);
    // By value, not by reference: callers pass surface.gpuDirty, which this
    // clears partway through.
    bool resolveRegion(GsSurface &surface, GsRegion region, std::string &error);
    void writeResolved(GsSurface &surface, GsRegion region, const uint8_t *pixels);
    bool createTexture(GsSurface &surface, std::string &error);
    void destroySurface(GsSurface &surface);
    void recomputePages(GsSurface &surface);
    void ensurePageIndex() const;

    // Point-samples the scaled texture down to one host RGBA8 image at GS
    // resolution, or the reverse. `staging` is reused across calls.
    bool downloadScaled(GsSurface &surface, const GsRegion &region,
                        std::vector<uint8_t> &out, std::string &error);
    bool uploadNative(GsSurface &surface, const GsRegion &region,
                      const std::vector<uint8_t> &pixels, std::string &error);

    SdlGpuDevice &m_device;
    GsVram &m_vram;
    uint32_t m_scale = 1u;
    std::vector<std::unique_ptr<GsSurface>> m_surfaces;
    // Identity-indexed lookup for the per-primitive target and texture-source
    // probes; scanning the growing surface list there costs real time.
    std::unordered_map<uint64_t, GsSurface *> m_surfaceByKey;
    // Colour surfaces indexed by the VRAM pages they cover, so a draw only
    // visits views its written pages can alias instead of every cached target.
    mutable std::array<std::vector<GsSurface *>, kGsPageCount> m_pageSurfaces;
    mutable bool m_pageIndexDirty = true;
    bool m_lazyPagesAvailable = true;
    uint32_t m_markStamp = 0u;
    // True once any depth view was created; lets touchesDepth skip the scan
    // for the 2D-only scenes that never use a Z buffer.
    bool m_hasDepth = false;
    uint64_t m_mutationEpoch = 0u;
    mutable uint64_t m_depthCacheEpoch = ~uint64_t{0};
    mutable GsPageSet m_depthLivePages{};
    std::vector<uint8_t> m_staging;
    struct CpuWords { uint64_t generation = 0u; uint64_t mask = 0u; };
    std::array<uint64_t, kGsPageCount> m_pageGeneration{};
    std::array<CpuWords, kGsVramBytes / 256u> m_cpuWords{};
    SDL_GPUTransferBuffer *m_upload = nullptr;
    uint32_t m_uploadCapacity = 0u;
    SDL_GPUTransferBuffer *m_patchArena = nullptr;
    uint32_t m_patchArenaCapacity = 0u;
    void *m_patchArenaMapped = nullptr;
    uint32_t m_patchArenaUsed = 0u;
    SDL_GPUCommandBuffer *m_patchCommands = nullptr;
    std::vector<uint8_t> m_patchStaging;
    std::vector<PendingPatchUpload> m_pendingPatches;
    // Resolves wait on their fence before the next one starts, so a single
    // download buffer can be reused instead of allocating one per resolve.
    SDL_GPUTransferBuffer *m_download = nullptr;
    uint32_t m_downloadCapacity = 0u;
    SDL_GPUTransferBuffer *ensureDownloadBuffer(size_t bytes, std::string &error);
    struct PendingCopy {
        SDL_GPUTexture *source = nullptr;
        SDL_GPUTexture *target = nullptr;
        uint32_t srcX = 0u, srcY = 0u, dstX = 0u, dstY = 0u, w = 0u, h = 0u;
        GsPageSet pages;
    };
    std::vector<PendingCopy> m_pendingCopies;
    // Per-page newest GPU owner, validated against pageVersion/pageGeneration.
    mutable std::array<GsSurface *, kGsPageCount> m_pageLatestOwner{};
    mutable std::array<uint64_t, kGsPageCount> m_pageOwnerVersion{};
    mutable std::array<uint64_t, kGsPageCount> m_pageOwnerGen{};
    struct SyncGroup {
        GsSurface *source = nullptr;
        std::vector<uint32_t> pages;
    };
    std::vector<SyncGroup> m_syncGroups;
    std::vector<GsSurface *> m_syncTouched;
    std::vector<uint32_t> m_syncCpuPages;
    std::function<bool()> m_gpuSync;
        GsTargetCacheStats m_stats{};
};


} // namespace tol::gfx
