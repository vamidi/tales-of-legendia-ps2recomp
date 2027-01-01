#include "gfx/backends/sdlgpu/sdlgpu_targets.h"

#include "runtime/tol_env.h"

#include "gfx/backends/sdlgpu/gs_page_watch.h"
#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "runtime/gs/gs_types.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/gs/ps2_gs_psmct32.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

namespace tol::gfx {

namespace {

// A GS buffer has no height register, so surfaces grow to fit what is drawn
// into them. The cap is generous next to the 1024-line maximum the CRTC can
// scan and keeps a nonsense scissor from asking for a huge allocation.
constexpr uint32_t kMaxSurfaceHeight = 2048u;
constexpr uint32_t kMaxSurfaceWidth = 2048u;

constexpr auto kBlockPositions = [] {
    std::array<std::array<uint32_t, 2>, 32> result{};
    for (uint32_t y = 0u; y < 4u; ++y)
        for (uint32_t x = 0u; x < 8u; ++x)
            result[GSPSMCT32::blockTable32[y][x]] = {x * 8u, y * 8u};
    return result;
}();

uint64_t ct32Words(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    if (x0 == 0u && y0 == 0u && x1 == 8u && y1 == 8u)
        return ~uint64_t(0u);
    uint64_t mask = 0u;
    for (uint32_t y = y0; y < y1; ++y)
        for (uint32_t x = x0; x < x1; ++x)
            mask |= uint64_t(1u) << GSPSMCT32::columnTable32[y][x];
    return mask;
}

void markDateDirtyCells(GsSurface &surface, const GsRegion &region) {
    if (region.empty() || surface.width == 0u || surface.height == 0u)
        return;
    const uint32_t cols = (surface.width + 63u) / 64u;
    const uint32_t rows = (surface.height + 31u) / 32u;
    if (cols == 0u || rows == 0u || cols * rows > kGsPageCount) {
        surface.dateSnapshotDirtyAll = true;
        return;
    }
    const uint32_t col0 = std::min(region.x0 / 64u, cols - 1u);
    const uint32_t col1 = std::min((region.x1 - 1u) / 64u, cols - 1u);
    const uint32_t row0 = std::min(region.y0 / 32u, rows - 1u);
    const uint32_t row1 = std::min((region.y1 - 1u) / 32u, rows - 1u);
    for (uint32_t row = row0; row <= row1; ++row)
        for (uint32_t col = col0; col <= col1; ++col)
            surface.dateSnapshotDirtyCells.set(row * cols + col);
}

void clearDateDirty(GsSurface &surface) {
    surface.dateSnapshotDirtyCells.reset();
    surface.dateSnapshotDirtyAll = false;
}

void addCpuPatch(GsSurface &surface, GsRegion region) {
    if (region.empty()) return;
    // Join rectangles only along a complete edge; bounding disjoint writes
    // would upload stale CPU pixels over their GPU-owned neighbours.
    for (auto it = surface.cpuPatches.rbegin(); it != surface.cpuPatches.rend(); ++it) {
        if (it->contains(region)) return;
        if ((it->x0 == region.x0 && it->x1 == region.x1 &&
             it->y0 <= region.y1 && region.y0 <= it->y1) ||
            (it->y0 == region.y0 && it->y1 == region.y1 &&
             it->x0 <= region.x1 && region.x0 <= it->x1)) {
            it->merge(region);
            return;
        }
    }
    surface.cpuPatches.push_back(region);
}

// A page-tiled CT32 view whose whole texture maps one-to-one onto VRAM pages
// at the given scale: the only views alias imports can copy on the GPU.
bool isNativeColorPages(const GsSurface &surface, uint32_t scale) {
    return surface.psm == GS_PSM_CT32 && surface.scale == scale &&
           (surface.base & 31u) == 0u && surface.width == surface.bufferWidth * 64u &&
           surface.height % 32u == 0u &&
           surface.pages.count() == surface.bufferWidth * (surface.height / 32u);
}

// A view whose texture has just been brought current for these pages (GPU
// copy or CPU patch) no longer owes local memory an upload for them. Keeping
// the page in uploadPages lets a later refresh overwrite GPU-drawn pixels
// with stale VRAM.
bool tracksPageUploads(const GsSurface &surface) {
    return surface.uploadPagesValid && surface.pageUploadCapable();
}

void clearUploadedPages(GsSurface &surface, const GsPageSet &pages) {
    if (pages.none() || !tracksPageUploads(surface))
        return;
    surface.uploadPages &= ~pages;
    if (surface.uploadPages.none())
        surface.needsUpload.clear();
}

uint64_t surfaceLookupKey(uint32_t base, uint32_t bufferWidth, uint32_t psm, bool depth) {
    return (static_cast<uint64_t>(base) << 20u) |
           (static_cast<uint64_t>(psm & 0x3fu) << 12u) |
           (static_cast<uint64_t>(bufferWidth & 0xffu) << 2u) |
           (depth ? 1u : 0u);
}

uint32_t packColorToPsm(uint32_t psm, const uint8_t *rgba) {
    switch (psm & 0x3fu) {
    case GS_PSM_CT24:
        return static_cast<uint32_t>(rgba[0]) |
               (static_cast<uint32_t>(rgba[1]) << 8u) |
               (static_cast<uint32_t>(rgba[2]) << 16u);
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
        // RGBA5551. The GS treats alpha at or above 0x80 as the set bit.
        return static_cast<uint32_t>(((rgba[0] >> 3u) & 0x1fu) |
                                     (((rgba[1] >> 3u) & 0x1fu) << 5u) |
                                     (((rgba[2] >> 3u) & 0x1fu) << 10u) |
                                     ((rgba[3] >= 0x80u) ? 0x8000u : 0u));
    case GS_PSM_CT32:
    default:
        return static_cast<uint32_t>(rgba[0]) |
               (static_cast<uint32_t>(rgba[1]) << 8u) |
               (static_cast<uint32_t>(rgba[2]) << 16u) |
               (static_cast<uint32_t>(rgba[3]) << 24u);
    }
}

void unpackPsmToColor(uint32_t psm, uint32_t value, uint8_t *rgba) {
    switch (psm & 0x3fu) {
    case GS_PSM_CT16:
    case GS_PSM_CT16S: {
        const uint32_t r = value & 0x1fu;
        const uint32_t g = (value >> 5u) & 0x1fu;
        const uint32_t b = (value >> 10u) & 0x1fu;
        rgba[0] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
        rgba[1] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
        rgba[2] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
        rgba[3] = ((value & 0x8000u) != 0u) ? 0x80u : 0u;
        break;
    }
    case GS_PSM_CT24:
        rgba[0] = static_cast<uint8_t>(value);
        rgba[1] = static_cast<uint8_t>(value >> 8u);
        rgba[2] = static_cast<uint8_t>(value >> 16u);
        rgba[3] = 0u;
        break;
    case GS_PSM_CT32:
    default:
        rgba[0] = static_cast<uint8_t>(value);
        rgba[1] = static_cast<uint8_t>(value >> 8u);
        rgba[2] = static_cast<uint8_t>(value >> 16u);
        rgba[3] = static_cast<uint8_t>(value >> 24u);
        break;
    }
}

// Ownership moves between local memory and the GPU on every transfer, draw and
// present, and getting that order wrong shows up as a buffer that is correct
// but blank. TOL_GFX_TRACE_TARGETS prints the moves.
bool traceEnabled() {
    static const bool enabled = [] {
        const char *value = tol::env::cstr("TOL_GFX_TRACE_TARGETS");
        return value != nullptr && *value != '\0';
    }();
    return enabled;
}

void traceSurface(const char *what, const GsSurface &surface, uint64_t extra = 0u) {
    if (!traceEnabled())
        return;
    std::fprintf(stderr,
                 "[target] %-10s %s base=%05x fbw=%u psm=%02x %ux%u scale=%u "
                 "gpuDirty=%ux%u upload=%ux%u undefined=%d extra=%llu\n",
                 what, surface.depth ? "Z" : "C", surface.base, surface.bufferWidth,
                 surface.psm, surface.width, surface.height, surface.scale,
                 surface.gpuDirty.width(), surface.gpuDirty.height(),
                 surface.needsUpload.width(), surface.needsUpload.height(),
                 surface.undefined ? 1 : 0, static_cast<unsigned long long>(extra));
}

} // namespace

GsTargetCache::GsTargetCache(SdlGpuDevice &device, GsVram &vram)
    : m_device(device), m_vram(vram) {}

GsTargetCache::~GsTargetCache() {
    reset();
}

void GsTargetCache::setScale(uint32_t scale) {
    const uint32_t clamped = std::clamp<uint32_t>(scale, 1u, 8u);
    if (clamped == m_scale)
        return;
    // Every texture is sized in scaled pixels, so none of them survive.
    reset();
    m_scale = clamped;
}

void GsTargetCache::reset() {
    m_pendingCopies.clear();
    m_pendingPatches.clear();
    m_pageLatestOwner.fill(nullptr);
    m_pageOwnerVersion.fill(0u);
    m_pageOwnerGen.fill(~uint64_t{0});
    m_syncGroups.clear();
    m_syncTouched.clear();
    m_syncCpuPages.clear();
    for (auto &surface : m_surfaces)
        destroySurface(*surface);
    m_surfaces.clear();
    m_surfaceByKey.clear();
    m_pageIndexDirty = true;
    // Shared per-page ownership for native CT32 views: views sync only the
    // pages they write or sample, instead of importing whole overlapping views.
    m_lazyPagesAvailable = true;
    m_hasDepth = false;
    m_pageGeneration.fill(0u);
    m_cpuWords.fill({});
    if (m_patchArenaMapped && m_device.valid())
        SDL_UnmapGPUTransferBuffer(m_device.handle(), m_patchArena);
    m_patchArenaMapped = nullptr;
    if (m_patchArena && m_device.valid())
        SDL_ReleaseGPUTransferBuffer(m_device.handle(), m_patchArena);
    m_patchArena = nullptr;
    m_patchArenaCapacity = 0u;
    m_patchArenaUsed = 0u;
    m_patchCommands = nullptr;
    if (m_upload && m_device.valid())
        SDL_ReleaseGPUTransferBuffer(m_device.handle(), m_upload);
    m_upload = nullptr;
    m_uploadCapacity = 0u;
    if (m_download && m_device.valid())
        SDL_ReleaseGPUTransferBuffer(m_device.handle(), m_download);
    m_download = nullptr;
    m_downloadCapacity = 0u;
}

void GsTargetCache::endPatchRecording() {
    if (m_patchArenaMapped && m_device.valid())
        SDL_UnmapGPUTransferBuffer(m_device.handle(), m_patchArena);
    m_patchArenaMapped = nullptr;
    m_patchArenaUsed = 0u;
    m_patchCommands = nullptr;
}

bool GsTargetCache::recordPendingCopies(SDL_GPUCommandBuffer *commands, std::string &error) {
    if (commands == nullptr)
        return false;
    if (m_pendingCopies.empty())
        return true;
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        error = std::string("SDL_BeginGPUCopyPass(target page import): ") + SDL_GetError();
        return false;
    }
    for (const PendingCopy &pending : m_pendingCopies) {
        SDL_GPUTextureLocation from{};
        from.texture = pending.source;
        from.x = pending.srcX;
        from.y = pending.srcY;
        SDL_GPUTextureLocation to{};
        to.texture = pending.target;
        to.x = pending.dstX;
        to.y = pending.dstY;
        SDL_CopyGPUTextureToTexture(copy, &from, &to, pending.w, pending.h, 1u, false);
    }
    SDL_EndGPUCopyPass(copy);
    m_pendingCopies.clear();
    return true;
}

bool GsTargetCache::pendingCopiesTouch(const GsPageSet &pages) const {
    if (pages.none())
        return false;
    for (const PendingCopy &copy : m_pendingCopies)
        if ((copy.pages & pages).any())
            return true;
    return false;
}

bool GsTargetCache::recordPendingPatches(SDL_GPUCommandBuffer *commands, std::string &error) {
    if (m_pendingPatches.empty())
        return true;
    if (!m_patchArenaMapped) {
        error = "deferred CPU patch upload has no mapped transfer buffer";
        return false;
    }
    size_t live = 0u;
    for (const PendingPatchUpload &pending : m_pendingPatches)
        live += (pending.surface && pending.surface->texture == pending.texture) ? 1u : 0u;
    if (live == 0u) {
        m_pendingPatches.clear();
        return true;
    }
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        error = std::string("SDL_BeginGPUCopyPass(pending patches): ") + SDL_GetError();
        return false;
    }
    for (const PendingPatchUpload &pending : m_pendingPatches) {
        if (!pending.surface || pending.surface->texture != pending.texture)
            continue;
        const uint32_t scale = std::max(pending.scale, 1u);
        const auto patchBytes = [scale](const GsRegion &region) {
            return (region.width() * scale * region.height() * scale * 4u + 255u) & ~255u;
        };
        uint32_t offset = pending.arenaOffset;
        for (const GsRegion &region : pending.regions) {
            SDL_GPUTextureTransferInfo source{};
            source.transfer_buffer = m_patchArena;
            source.offset = offset;
            source.pixels_per_row = region.width() * scale;
            source.rows_per_layer = region.height() * scale;
            SDL_GPUTextureRegion destination{};
            destination.texture = pending.texture;
            destination.x = region.x0 * scale;
            destination.y = region.y0 * scale;
            destination.w = region.width() * scale;
            destination.h = region.height() * scale;
            destination.d = 1u;
            SDL_UploadToGPUTexture(copy, &source, &destination, false);
            offset += patchBytes(region);
        }
    }
    SDL_EndGPUCopyPass(copy);
    m_pendingPatches.clear();
    return true;
}

bool GsTargetCache::flushPendingCopies(std::string &error) {
    if (!hasPendingCopies())
        return true;
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(m_device.handle());
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(target page import): ") + SDL_GetError();
        return false;
    }
    beginPatchRecording(commands);
    std::string patchError;
    if (!recordPendingPatches(commands, patchError) || !recordPendingCopies(commands, error)) {
        endPatchRecording();
        SDL_CancelGPUCommandBuffer(commands);
        if (error.empty())
            error = std::move(patchError);
        return false;
    }
    endPatchRecording();
    if (!SDL_SubmitGPUCommandBuffer(commands)) {
        error = std::string("SDL_SubmitGPUCommandBuffer(target page import): ") + SDL_GetError();
        return false;
    }
    return true;
}

SDL_GPUTransferBuffer *GsTargetCache::ensureDownloadBuffer(size_t bytes, std::string &error) {
    SDL_GPUDevice *device = m_device.handle();
    if (m_download && m_downloadCapacity >= bytes)
        return m_download;
    if (!device) {
        error = "SDL GPU device is not available for resolve download";
        return nullptr;
    }
    if (m_download)
        SDL_ReleaseGPUTransferBuffer(device, m_download);
    SDL_GPUTransferBufferCreateInfo transferInfo{};
    transferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    transferInfo.size = static_cast<uint32_t>(bytes);
    m_download = SDL_CreateGPUTransferBuffer(device, &transferInfo);
    m_downloadCapacity = m_download ? static_cast<uint32_t>(bytes) : 0u;
    if (!m_download) {
        error = std::string("SDL_CreateGPUTransferBuffer(resolve): ") + SDL_GetError();
        return nullptr;
    }
    return m_download;
}

void GsTargetCache::destroySurface(GsSurface &surface) {
    if (surface.texture && m_device.valid())
        SDL_ReleaseGPUTexture(m_device.handle(), surface.texture);
    surface.texture = nullptr;
    if (surface.dateSnapshot && m_device.valid())
        SDL_ReleaseGPUTexture(m_device.handle(), surface.dateSnapshot);
    surface.dateSnapshot = nullptr;
    surface.dateSnapshotValid = false;
    clearDateDirty(surface);
}

void GsTargetCache::recomputePages(GsSurface &surface) {
    surface.pages.reset();
    gsMarkPages(surface.pages, surface.base, surface.bufferWidth, surface.psm,
                surface.width, surface.height);
    surface.refreshGeometry();
    if (!surface.depth &&
        (!isNativeColorPages(surface, surface.scale) || !surface.pageUploadCapable()))
        m_lazyPagesAvailable = false;
}

bool GsTargetCache::createTexture(GsSurface &surface, std::string &error) {
    if (!m_device.valid()) {
        error = "SDL GPU device is not available";
        return false;
    }
    if (!flushPendingCopies(error))
        return false;
    if (surface.texture)
        SDL_ReleaseGPUTexture(m_device.handle(), surface.texture);
    surface.texture = nullptr;
    if (surface.dateSnapshot)
        SDL_ReleaseGPUTexture(m_device.handle(), surface.dateSnapshot);
    surface.dateSnapshot = nullptr;
    surface.dateSnapshotValid = false;
    clearDateDirty(surface);

    SDL_GPUTextureCreateInfo info{};
    info.type = SDL_GPU_TEXTURETYPE_2D;
    info.width = surface.width * surface.scale;
    info.height = surface.height * surface.scale;
    info.layer_count_or_depth = 1u;
    info.num_levels = 1u;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;
    if (surface.depth) {
        info.format = m_device.depthFormat();
        info.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
    } else {
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        // SAMPLER so a target can later be sampled as a texture, which is how
        // render-to-texture is handled without a round trip through memory.
        info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    }

    surface.texture = SDL_CreateGPUTexture(m_device.handle(), &info);
    if (!surface.texture) {
        error = std::string("SDL_CreateGPUTexture(render target): ") + SDL_GetError();
        return false;
    }
    surface.undefined = true;
    return true;
}

GsSurface *GsTargetCache::acquire(uint32_t base,
                                  uint32_t bufferWidth,
                                  uint32_t psm,
                                  bool depth,
                                  uint32_t minWidth,
                                  uint32_t minHeight,
                                  std::string &error) {
    bufferWidth = std::max<uint32_t>(bufferWidth, 1u);
    // A GS colour buffer is always FBW*64 pixels wide: the FBW field is the
    // page stride, and draws beyond it do not widen the buffer. Growing the
    // texture past that stride (a 256-wide / fbw=4 atlas view under a 512-wide
    // scissor, say) breaks the page arithmetic every resolve/import relies on.
    (void)minWidth;
    const uint32_t wantWidth = std::clamp<uint32_t>(bufferWidth * 64u, 1u, kMaxSurfaceWidth);
    const uint32_t wantHeight = std::clamp(minHeight, 1u, kMaxSurfaceHeight);

    const uint64_t lookupKey = surfaceLookupKey(base, bufferWidth, psm, depth);
    if (auto found = m_surfaceByKey.find(lookupKey); found != m_surfaceByKey.end()) {
        GsSurface &surface = *found->second;
        if (wantWidth <= surface.width && wantHeight <= surface.height)
            return &surface;

        // Growing loses the old contents unless they are preserved. Resolving
        // first and letting the reload path bring them back keeps that simple
        // and correct; growth happens a handful of times per scene.
        if (!surface.depth && !surface.gpuDirty.empty() &&
            !resolveSurface(surface, error))
            return nullptr;
        ++m_mutationEpoch;
        surface.width = std::max(surface.width, wantWidth);
        surface.height = std::max(surface.height, wantHeight);
        if (!createTexture(surface, error))
            return nullptr;
        recomputePages(surface);
        if (!surface.depth && surface.pageUploadCapable()) {
            surface.uploadPages = surface.pages;
            surface.uploadPagesValid = true;
        }
        m_pageIndexDirty = true;
        m_pageOwnerGen.fill(~uint64_t{0});
        surface.gpuDirty.clear();
        surface.ownedPages.reset();
        surface.setNeedsUploadWhole();
        if (!surface.depth && surface.pageUploadCapable()) {
            surface.uploadPages = surface.pages;
            surface.uploadPagesValid = true;
        }
        return &surface;
    }

    auto created = std::make_unique<GsSurface>();
    created->base = base;
    created->bufferWidth = bufferWidth;
    created->psm = psm;
    created->depth = depth;
    if (depth)
        m_hasDepth = true;
    created->width = wantWidth;
    created->height = wantHeight;
    created->scale = m_scale;
    if (!createTexture(*created, error))
        return nullptr;
    recomputePages(*created);
    // A colour surface starts by adopting whatever local memory already holds,
    // which is how a buffer the game filled with transfers becomes drawable.
    created->setNeedsUploadWhole();
    if (!created->depth && created->pageUploadCapable()) {
        created->uploadPages = created->pages;
        created->uploadPagesValid = true;
    }
    ++m_stats.surfacesCreated;
    ++m_mutationEpoch;
    traceSurface("create", *created);
    m_pageIndexDirty = true;
    m_surfaces.push_back(std::move(created));
    GsSurface *createdSurface = m_surfaces.back().get();
    m_surfaceByKey.emplace(lookupKey, createdSurface);
    return createdSurface;
}

GsSurface *GsTargetCache::findColorSurface(uint32_t base, uint32_t psm, uint32_t bufferWidth) const {
    // Two surfaces can share (base, psm) with different geometry: the boot-time clear created a 640x896 /
    // fbw=10 view of page 0 before the game programmed its 512x448 / fbw=8 display. Returning the first match
    // handed the presenter the stale view, whose needsUpload is kept dirty by draws landing in the other view's
    // pages - so the present path never used the GPU texture and every frame came out black. Prefer the surface
    // whose FBW matches the caller's display setup.
    if (bufferWidth != 0u) {
        for (const auto &candidate : m_surfaces) {
            if (!candidate->depth && candidate->base == base && candidate->psm == psm &&
                candidate->bufferWidth == bufferWidth)
                return candidate.get();
        }
    }
    for (const auto &candidate : m_surfaces) {
        if (!candidate->depth && candidate->base == base && candidate->psm == psm)
            return candidate.get();
    }
    return nullptr;
}

GsSurface *GsTargetCache::findColorSurfaceAtBase(uint32_t base) const {
    // Prefer a surface that actually holds GPU-drawn pixels; otherwise report the first colour surface in the
    // page so a caller can at least see that the page exists. Overlapping surfaces in one page are normal (a
    // stale 640x896 view plus the live 512x448 one), so "the page was written" is the OR across all of them.
    GsSurface *first = nullptr;
    for (const auto &candidate : m_surfaces) {
        if (candidate->depth || candidate->base != base)
            continue;
        if (candidate->ownsAnything())
            return candidate.get();
        if (first == nullptr)
            first = candidate.get();
    }
    return first;
}

namespace {
bool sampleCompatible(const GsSurface &surface, uint32_t base, uint32_t psm, uint32_t bufferWidth) {
    const bool compatible = surface.psm == psm || (surface.psm == GS_PSM_CT32 && psm == GS_PSM_CT24);
    return !surface.depth && surface.base == base && compatible &&
           surface.bufferWidth == std::max<uint32_t>(bufferWidth, 1u) && !surface.undefined;
}
}

GsSurface *GsTargetCache::sampleCandidate(uint32_t base, uint32_t psm, uint32_t bufferWidth) const {
    const uint32_t wantedWidth = std::max<uint32_t>(bufferWidth, 1u);
    if (auto found = m_surfaceByKey.find(surfaceLookupKey(base, wantedWidth, psm, false));
        found != m_surfaceByKey.end() && sampleCompatible(*found->second, base, psm, bufferWidth))
        return found->second;
    if (psm == GS_PSM_CT24) {
        if (auto found = m_surfaceByKey.find(surfaceLookupKey(base, wantedWidth, GS_PSM_CT32, false));
            found != m_surfaceByKey.end() && sampleCompatible(*found->second, base, psm, bufferWidth))
            return found->second;
    }
    return nullptr;
}

GsSurface *GsTargetCache::findSampleSource(uint32_t base, uint32_t psm,
                                           uint32_t bufferWidth) {
    auto readyToSample = [&](GsSurface &surface) -> GsSurface * {
        // Native CT32 can upload exact CPU patches alongside owned GPU pages.
        // Other mixed views still require a resolve before sampling.
        if (!surface.cpuPatches.empty()) {
            std::string error;
            if (!applyCpuPatches(surface, error))
                return nullptr;
        }
        if (!surface.needsUpload.empty()) {
            if (!surface.gpuDirty.empty() &&
                !(surface.psm == GS_PSM_CT32 &&
                  (surface.base & 31u) == 0u && surface.width == surface.bufferWidth * 64u &&
                  surface.height % 32u == 0u))
                return nullptr;
            std::string refreshError;
            if (!prepareColorView(surface, refreshError) || !refresh(surface, refreshError))
                return nullptr;
        }
        return &surface;
    };
    // Normal case: a surface already exists for the exact view, so resolve it
    // directly instead of scanning every cached target for each textured draw.
    if (psm != GS_PSM_CT24) {
        const uint32_t wantedWidth = std::max<uint32_t>(bufferWidth, 1u);
        if (auto found = m_surfaceByKey.find(surfaceLookupKey(base, wantedWidth, psm, false));
            found != m_surfaceByKey.end() &&
            sampleCompatible(*found->second, base, psm, bufferWidth)) {
            if (GsSurface *ready = readyToSample(*found->second))
                return ready;
        }
    }
    for (const auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (!sampleCompatible(surface, base, psm, bufferWidth))
            continue;
        if (GsSurface *ready = readyToSample(surface))
            return ready;
    }
    return nullptr;
}

// Which part of a surface a set of local-memory pages covers. Pages tile the
// surface in the PSM's page geometry, so this is arithmetic rather than a
// search; the result is a bounding box, which over-covers a scattered set but
// never under-covers one.
GsRegion GsTargetCache::regionForPages(const GsSurface &surface,
                                       const GsPageSet &pages) const {
    GsRegion region{};
    const GsPageExtent extent = gsPageExtent(surface.psm);
    if (!extent.valid())
        return surface.wholeRegion();

    const uint32_t pixelsPerRow = std::max<uint32_t>(surface.bufferWidth, 1u) * 64u;
    const uint32_t pagesPerRow = std::max<uint32_t>(pixelsPerRow / extent.width, 1u);
    const uint32_t basePage = (surface.base >> 5u) % kGsPageCount;
    const uint32_t pageRows = (surface.height + extent.height - 1u) / extent.height;

    const uint32_t cells = pageRows * pagesPerRow;
    // Walk the set pages rather than every cell of the surface: wrapped layers
    // span hundreds of pages but a batch usually dirties a handful.
    pages.forEachSet([&](uint32_t page) {
        const uint32_t relative = (page + kGsPageCount - basePage) % kGsPageCount;
        if (relative >= cells)
            return;
        const uint32_t row = relative / pagesPerRow;
        const uint32_t column = relative % pagesPerRow;
        const uint32_t x0 = column * extent.width;
        const uint32_t y0 = row * extent.height;
        region.merge({x0, y0, std::min(x0 + extent.width, surface.width),
                      std::min(y0 + extent.height, surface.height)});
    });
    return region;
}

void GsTargetCache::ensurePageIndex() const {
    if (!m_pageIndexDirty)
        return;
    for (auto &list : m_pageSurfaces)
        list.clear();
    for (auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (surface.depth)
            continue;
        surface.pages.forEachSet(
            [&](uint32_t page) { m_pageSurfaces[page].push_back(&surface); });
    }
    m_pageIndexDirty = false;
}

void GsTargetCache::markDrawn(GsSurface &surface, const GsRegion &region,
                              const GsPageSet *exactPages) {
    ++m_mutationEpoch;
    GsRegion clipped = region;
    clipped.x1 = std::min(clipped.x1, surface.width);
    clipped.y1 = std::min(clipped.y1, surface.height);
    surface.gpuDirty.merge(clipped);
    markDateDirtyCells(surface, clipped);
    surface.undefined = false;
    GsPageSet writtenPages;
    if (exactPages != nullptr && exactPages->any()) {
        writtenPages = *exactPages;
    } else {
        gsMarkPages(writtenPages, surface.base, surface.bufferWidth, surface.psm,
                    clipped.width(), clipped.height(), clipped.x0, clipped.y0);
    }
    surface.ownedPages |= writtenPages;
    surface.uploadPages &= ~writtenPages;
    // A word at a time: this runs for every batch drawn.
    writtenPages.forEachSet([&](uint32_t page) {
        surface.pageVersion[page] = ++m_pageGeneration[page];
    });
    // Usually a batch touches one or two VRAM page cells. Mapping those few
    // physical pages into each aliasing view directly avoids a full page-grid
    // walk of every other surface for every batch (many offscreen layers wrap
    // more than a quarter of VRAM and overlap).
    uint32_t writtenCells[16];
    uint32_t writtenCellCount = 0u;
    if (surface.geometry.cellMapped && !clipped.empty()) {
        const GsPageExtent &extent = surface.geometry.extent;
        const uint32_t pagesPerRow = surface.geometry.pagesPerRow;
        const uint32_t pageRows = surface.geometry.pageRows;
        const uint32_t col0 = clipped.x0 / extent.width;
        const uint32_t col1 = std::min((clipped.x1 - 1u) / extent.width,
                                       pagesPerRow - 1u);
        const uint32_t row0 = clipped.y0 / extent.height;
        const uint32_t row1 = std::min((clipped.y1 - 1u) / extent.height,
                                       pageRows - 1u);
        const uint32_t count = (col1 - col0 + 1u) * (row1 - row0 + 1u);
        if (count <= 16u) {
            const uint32_t basePage = surface.geometry.basePage;
            for (uint32_t row = row0; row <= row1; ++row) {
                for (uint32_t column = col0; column <= col1; ++column) {
                    uint32_t page = basePage + row * pagesPerRow + column;
                    if (page >= kGsPageCount)
                        page -= kGsPageCount;
                    writtenCells[writtenCellCount++] = page;
                }
            }
        }
    }
    auto markAlias = [&](GsSurface &other) {
        // Under shared page ownership a view's pages are pulled on demand
        // from the current owner, so a sibling view needs no upload marker.
        if (m_lazyPagesAvailable && !other.depth &&
            isNativeColorPages(other, other.scale) && other.pageUploadCapable() &&
            isNativeColorPages(surface, surface.scale) && surface.pageUploadCapable() &&
            other.scale == surface.scale)
            return;
        const bool tracksUpload = other.uploadPagesValid && other.geometry.pageUpload;
        // Nothing left to record once the upload rectangle already covers the
        // whole surface and page tracking is unavailable.
        if (!tracksUpload && other.needsUpload.contains(other.wholeRegion()))
            return;
        // Every shared page this draw wrote is already queued for upload.
        if (tracksUpload && (writtenPages & other.pages & ~other.uploadPages).none())
            return;
        const GsSurface::PageGeometry &geo = other.geometry;
        if (writtenCellCount == 0u || !geo.cellMapped) {
            other.needsUpload.merge(regionForPages(other, writtenPages));
            if (tracksUpload)
                other.uploadPages |= (writtenPages & other.pages);
            return;
        }
        const GsPageExtent &otherExtent = geo.extent;
        const uint32_t otherPagesPerRow = geo.pagesPerRow;
        const uint32_t otherCells = geo.pageCells;
        const uint32_t otherBase = geo.basePage;
        for (uint32_t i = 0u; i < writtenCellCount; ++i) {
            const uint32_t page = writtenCells[i];
            if (!other.pages[page])
                continue;
            if (tracksUpload)
                other.uploadPages.set(page);
            const uint32_t relative = (page >= otherBase) ? (page - otherBase)
                                                          : (page + kGsPageCount - otherBase);
            if (relative >= otherCells)
                continue;
            const uint32_t row = relative / otherPagesPerRow;
            const uint32_t column = relative % otherPagesPerRow;
            const uint32_t x0 = column * otherExtent.width;
            const uint32_t y0 = row * otherExtent.height;
            other.needsUpload.merge(
                {x0, y0, std::min(x0 + otherExtent.width, other.width),
                 std::min(y0 + otherExtent.height, other.height)});
        }
    };
    const bool lazyOwner = m_lazyPagesAvailable && lazyPageSyncCapable(surface);
    if (writtenPages.any() && lazyOwner) {
        // Shared-page mode keeps one owner per physical page: whichever view
        // draws a page last holds its latest content. Other views drop their
        // claim here so their next draw/sample sees the page as foreign and
        // pulls it from this surface in syncSurfacePages instead of sampling
        // their own now-stale texture.
        ensurePageIndex();
        writtenPages.forEachSet([&](uint32_t page) {
            for (GsSurface *candidate : m_pageSurfaces[page]) {
                GsSurface &other = *candidate;
                if (&other == &surface || other.depth || !other.ownedPages.test(page))
                    continue;
                other.ownedPages.reset(page);
                if (other.ownedPages.none())
                    other.gpuDirty.clear();
                else
                    other.gpuDirty = regionForPages(other, other.ownedPages);
            }
            m_pageLatestOwner[page] = &surface;
            m_pageOwnerVersion[page] = surface.pageVersion[page];
            m_pageOwnerGen[page] = m_pageGeneration[page];
        });
    } else if (writtenPages.any() && !lazyOwner) {
        ensurePageIndex();
        if (++m_markStamp == 0u) {
            for (auto &candidate : m_surfaces)
                candidate->markStamp = 0u;
            m_markStamp = 1u;
        }
        writtenPages.forEachSet([&](uint32_t page) {
            for (GsSurface *candidate : m_pageSurfaces[page]) {
                GsSurface &other = *candidate;
                if (&other == &surface || other.markStamp == m_markStamp)
                    continue;
                other.markStamp = m_markStamp;
                markAlias(other);
            }
        });
    }
    // The texture is now ahead of local memory here, so a pending upload of the
    // same region would undo the draw.
    if (surface.needsUpload.empty())
        return;
    if (tracksPageUploads(surface) && surface.uploadPages.none()) {
        surface.needsUpload.clear();
        return;
    }
    if (clipped.contains(surface.needsUpload))
        surface.clearNeedsUpload();
}

void GsTargetCache::overwriteAll(GsSurface &surface) {
    ++m_mutationEpoch;
    ensurePageIndex();
    m_pageOwnerGen.fill(~uint64_t{0});
    surface.cpuPatches.clear();
    surface.needsUpload.clear();
    surface.uploadPages.reset();
    surface.uploadPagesValid = surface.pageUploadCapable();
    surface.pages.forEachSet([&](uint32_t page) {
        for (GsSurface *candidate : m_pageSurfaces[page]) {
            GsSurface &other = *candidate;
            if (&other == &surface || other.depth || !other.ownedPages.test(page))
                continue;
            other.ownedPages.reset(page);
            other.dateSnapshotValid = false;
            clearDateDirty(other);
            if (other.ownedPages.none())
                other.gpuDirty.clear();
            else
                other.gpuDirty = regionForPages(other, other.ownedPages);
        }
    });
    markDrawn(surface, surface.wholeRegion());
}

bool GsTargetCache::touchesDepth(const GsPageSet &pages) const {
    // Only a depth view that has been rendered into and not yet retired can
    // hold GPU-owned Z bytes that a colour write aliases. Retired views are
    // undefined and start clean on their next use, so they must not stall
    // every later colour draw whose pages happen to share the range.
    if (!m_hasDepth)
        return false;
    if (m_depthCacheEpoch != m_mutationEpoch) {
        m_depthCacheEpoch = m_mutationEpoch;
        m_depthLivePages.reset();
        for (const auto &candidate : m_surfaces) {
            const GsSurface &surface = *candidate;
            if (surface.depth && !surface.undefined)
                m_depthLivePages |= surface.pages;
        }
    }
    return (m_depthLivePages & pages).any();
}

void GsTargetCache::invalidateDepthAliases(const GsPageSet &pages) {
    ++m_mutationEpoch;
    for (auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (!surface.depth || (surface.pages & pages).none())
            continue;
        // The colour write overwrote Z bytes in shared GS pages; the separate
        // depth texture no longer matches local memory. Start it clean on its
        // next use (the title draws rely on a colour-to-Z overwrite clearing
        // the depth that would otherwise reject the logo).
        traceSurface("depth-discard", surface);
        surface.undefined = true;
        surface.gpuDirty.clear();
        surface.ownedPages.reset();
        ++m_stats.depthDiscards;
    }
}

void GsTargetCache::invalidate(const GsPageSet &pages, bool preserveOwned) {
    ++m_mutationEpoch;
    if (!preserveOwned)
        m_pageOwnerGen.fill(~uint64_t{0});
    // TOL_TRACE_GSFRAME=1: who dirties local memory after a refresh? Every call here re-merges
    // needsUpload, which is what pins the presenter to the local-memory path on the next present.
    static const bool sTraceFrame = tol::env::present("TOL_TRACE_GSFRAME");
    if (sTraceFrame) {
        static uint32_t sInvalidate = 0u;
        ++sInvalidate;
        if (sInvalidate <= 10u || (sInvalidate % 100u) == 0u)
            std::fprintf(stderr, "[gsinval] #%u pages=%zu preserveOwned=%d\n", sInvalidate,
                         static_cast<size_t>(pages.count()), preserveOwned ? 1 : 0);
    }
    for (auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if ((surface.pages & pages).none())
            continue;
        surface.dateSnapshotValid = false;
        clearDateDirty(surface);
        if (preserveOwned && !surface.depth && !surface.gpuDirty.empty()) {
            const GsPageSet partial = pages & ~surface.ownedPages;
            surface.needsUpload.merge(regionForPages(surface, partial));
            if (surface.uploadPagesValid && surface.pageUploadCapable())
                surface.uploadPages |= (partial & surface.pages);
            continue;
        }
        if (surface.depth) {
            // Depth is never read back, so a host write to its region simply
            // retires the texture; the next acquire starts clean.
            traceSurface("depth-discard", surface);
            surface.undefined = true;
            surface.gpuDirty.clear();
            surface.ownedPages.reset();
            ++m_stats.depthDiscards;
            continue;
        }

        const GsRegion written = regionForPages(surface, pages);
        if (written.empty())
            continue;

        // Local memory is authoritative for this region now, so the texture
        // must not be resolved back over it. Anything the GPU still owned there
        // was resolved before the write landed (see Impl::settleFor); leaving
        // it marked dirty lets a stale surface overwrite the new contents at
        // the next resolve, which blanked the display buffer.
        surface.needsUpload.merge(written);
        if (surface.uploadPagesValid && surface.pageUploadCapable())
            surface.uploadPages |= (pages & surface.pages);
        surface.ownedPages &= ~pages;
        if (surface.ownedPages.none() || written.contains(surface.gpuDirty)) {
            surface.gpuDirty.clear();
            surface.ownedPages.reset();
        }
        traceSurface("invalidate", surface);
    }
}

namespace {
// Whole CT32 pages: each GS page is one 64x32 cell of the surface (a block
// scale times that when upscaled), so host writes can be patched in and
// uploads done page by page. `anyScale` accepts an upscaled one too.
bool nativeCt32(const GsSurface &surface, bool anyScale = false) {
    return surface.psm == GS_PSM_CT32 && (anyScale || surface.scale == 1u) && (surface.base & 31u) == 0u &&
           surface.width == surface.bufferWidth * 64u &&
           surface.pages.count() == surface.bufferWidth * ((surface.height + 31u) / 32u) &&
           !surface.undefined;
}
}

GsSurface *GsTargetCache::nativeOwner(const GsPageSet &pages, bool allowScaled) {
    GsSurface *owner = nullptr;
    const size_t pageCount = pages.count();
    if (pageCount <= 4u) {
        ensurePageIndex();
        bool multiple = false;
        pages.forEachSet([&](uint32_t page) {
            if (multiple)
                return;
            for (GsSurface *candidate : m_pageSurfaces[page]) {
                GsSurface &surface = *candidate;
                if (surface.depth || surface.gpuDirty.empty() ||
                    (surface.ownedPages & pages).none())
                    continue;
                if (owner && owner != &surface) {
                    multiple = true;
                    return;
                }
                owner = &surface;
            }
        });
        if (multiple)
            return nullptr;
    } else {
        for (auto &candidate : m_surfaces) {
            GsSurface &surface = *candidate;
            if (surface.depth || surface.gpuDirty.empty() ||
                (surface.ownedPages & pages).none())
                continue;
            if (owner)
                return nullptr;
            owner = &surface;
        }
    }
    if (!owner || !nativeCt32(*owner, allowScaled) || (pages & ~owner->pages).any()) {
        return nullptr;
    }
    return owner;
}

GsSurface *GsTargetCache::samplingView(const GsPageSet &pages) const {
    for (const auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (surface.depth || surface.psm != GS_PSM_CT32 || surface.scale != 1u)
            continue;
        if (!isNativeColorPages(surface, 1u) || !surface.pageUploadCapable())
            continue;
        if ((pages & ~surface.pages).none())
            return &surface;
    }
    return nullptr;
}

void GsTargetCache::releaseOwnedPages(const GsPageSet &pages) {
    if (pages.none())
        return;
    ++m_mutationEpoch;
    ensurePageIndex();
    pages.forEachSet([&](uint32_t page) {
        m_pageOwnerGen[page] = ~uint64_t{0};
        for (GsSurface *candidate : m_pageSurfaces[page]) {
            GsSurface &surface = *candidate;
            if (surface.depth || !surface.ownedPages.test(page))
                continue;
            surface.ownedPages.reset(page);
            if (surface.ownedPages.none()) {
                surface.ownedPages.reset();
                surface.gpuDirty.clear();
            } else {
                surface.gpuDirty = regionForPages(surface, surface.ownedPages);
            }
        }
    });
}

GsSurface *GsTargetCache::pageOwner(uint32_t page) const {
    ensurePageIndex();
    GsSurface *cached = m_pageLatestOwner[page];
    if (cached != nullptr && !cached->depth &&
        m_pageOwnerGen[page] == m_pageGeneration[page] &&
        cached->ownedPages.test(page) &&
        cached->pageVersion[page] == m_pageOwnerVersion[page] &&
        isNativeColorPages(*cached, cached->scale)) {
        return cached;
    }
    GsSurface *owner = nullptr;
    for (GsSurface *candidate : m_pageSurfaces[page]) {
        GsSurface &cand = *candidate;
        if (cand.depth || !cand.ownedPages.test(page))
            continue;
        if (!isNativeColorPages(cand, cand.scale))
            continue;
        if (!owner || cand.pageVersion[page] > owner->pageVersion[page])
            owner = &cand;
    }
    m_pageLatestOwner[page] = owner;
    m_pageOwnerVersion[page] = owner != nullptr ? owner->pageVersion[page] : 0u;
    m_pageOwnerGen[page] = m_pageGeneration[page];
    return owner;
}

bool GsTargetCache::canPatchHostWrite(const GsPageSet &pages) const {
    bool owned = false;
    for (const auto &candidate : m_surfaces) {
        const GsSurface &surface = *candidate;
        if (surface.depth || surface.gpuDirty.empty() || (surface.pages & pages).none())
            continue;
        owned = true;
        // Pending uploads are fine: a patch only lands in pages the GPU owns,
        // and a whole-page surface refreshes only the pages it does not.
        if (!nativeCt32(surface, true) || surface.height % 32u != 0u)
            return false;
    }
    return owned;
}

void GsTargetCache::patchHostWrite(const GsPageSet &pages, const GsPageSet &covered,
                                   uint32_t base, uint32_t bw, uint32_t x, uint32_t y,
                                   uint32_t width, uint32_t firstPixel, uint32_t endPixel) {
    ++m_mutationEpoch;
    // Surfaces currently owning any page of this write; filtering once beats
    // walking every aliasing view for every 8x8 block.
    std::vector<GsSurface *> patchOwners;
    patchOwners.reserve(8u);
    for (auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (surface.depth || surface.gpuDirty.empty() || (surface.pages & pages).none())
            continue;
        if ((surface.ownedPages & pages).any())
            patchOwners.push_back(&surface);
    }
    // Whole pages fully overwritten by this transfer need no 8x8 block walk:
    // the VRAM words and the per-view cell patches are exact page rectangles.
    if (covered.any()) {
        covered.forEachSet([&](uint32_t page) {
            const uint32_t block0 = page * 32u;
            for (uint32_t i = 0u; i < 32u; ++i)
                m_cpuWords[block0 + i] = {m_pageGeneration[page], ~uint64_t(0u)};
            for (GsSurface *candidate : patchOwners) {
                GsSurface &surface = *candidate;
                if (!surface.ownedPages.test(page))
                    continue;
                const uint32_t basePage = surface.geometry.basePage;
                const uint32_t relativePage =
                    (page >= basePage) ? (page - basePage) : (page + kGsPageCount - basePage);
                const uint32_t dx = (relativePage % surface.bufferWidth) * 64u;
                const uint32_t dy = (relativePage / surface.bufferWidth) * 32u;
                addCpuPatch(surface, {dx, dy, std::min(dx + 64u, surface.width),
                                      std::min(dy + 32u, surface.height)});
            }
        });
    }
    auto patchRect = [&](const GsRegion &rect) {
        for (uint32_t ty = rect.y0; ty < rect.y1;) {
            const uint32_t ey = std::min(rect.y1, (ty | 7u) + 1u);
            for (uint32_t tx = rect.x0; tx < rect.x1;) {
                const uint32_t ex = std::min(rect.x1, (tx | 7u) + 1u);
                const uint32_t block =
                    ((((base >> 5u) + (ty >> 5u) * bw + (tx >> 6u)) << 5u) +
                     (base & 31u) + GSPSMCT32::blockTable32[(ty >> 3u) & 3u][(tx >> 3u) & 7u]) &
                    0x3fffu;
                const uint32_t page = block >> 5u;
                if (covered.any() && covered.test(page)) {
                    tx = ex;
                    continue;
                }
                auto &words = m_cpuWords[block];
                if (words.generation != m_pageGeneration[page])
                    words = {m_pageGeneration[page], 0u};
                words.mask |= ct32Words(tx & 7u, ty & 7u, ((ex - 1u) & 7u) + 1u, ((ey - 1u) & 7u) + 1u);
                for (GsSurface *candidate : patchOwners) {
                    GsSurface &surface = *candidate;
                    if (!surface.ownedPages.test(page))
                        continue;
                    const uint32_t basePage = surface.geometry.basePage;
                    const uint32_t relativePage =
                        (page >= basePage) ? (page - basePage) : (page + kGsPageCount - basePage);
                    const auto position = kBlockPositions[block & 31u];
                    const uint32_t dx = (relativePage % surface.bufferWidth) * 64u + position[0] + (tx & 7u);
                    const uint32_t dy = (relativePage / surface.bufferWidth) * 32u + position[1] + (ty & 7u);
                    addCpuPatch(surface, {dx, dy, std::min(dx + ex - tx, surface.width),
                                          std::min(dy + ey - ty, surface.height)});
                }
                tx = ex;
            }
            ty = ey;
        }
    };
    // A byte payload may finish midway through a row or even a packed pixel.
    // Only completed pixels reported by the transfer engine are authoritative.
    if (firstPixel < endPixel && firstPixel % width != 0u) {
        const uint32_t count = std::min(endPixel - firstPixel, width - firstPixel % width);
        patchRect({x + firstPixel % width, y + firstPixel / width,
                   x + firstPixel % width + count, y + firstPixel / width + 1u});
        firstPixel += count;
    }
    const uint32_t rows = (endPixel - firstPixel) / width;
    if (rows != 0u) {
        patchRect({x, y + firstPixel / width, x + width, y + firstPixel / width + rows});
        firstPixel += rows * width;
    }
    if (firstPixel < endPixel)
        patchRect({x, y + firstPixel / width, x + endPixel - firstPixel, y + firstPixel / width + 1u});
    invalidate(pages, true);
}

void GsTargetCache::markReadPagesCt32(GsPageSet &pages, uint32_t base, uint32_t bw,
                                     const GsRegion &region) const {
    for (uint32_t y = region.y0; y < region.y1;) {
        const uint32_t ey = std::min(region.y1, (y | 7u) + 1u);
        for (uint32_t x = region.x0; x < region.x1;) {
            const uint32_t ex = std::min(region.x1, (x | 7u) + 1u);
            const uint32_t block = (GSPSMCT32::addrPSMCT32(base, bw, x, y) >> 8u) & 0x3fffu;
            const uint32_t page = block >> 5u;
            const auto &words = m_cpuWords[block];
            const uint64_t wanted = ct32Words(x & 7u, y & 7u, ((ex - 1u) & 7u) + 1u, ((ey - 1u) & 7u) + 1u);
            if (words.generation != m_pageGeneration[page] || (words.mask & wanted) != wanted)
                pages.set(page);
            x = ex;
        }
        y = ey;
    }
}

bool GsTargetCache::ownsAny(const GsPageSet &pages) const {
    if (pages.none())
        return false;
    ensurePageIndex();
    bool owned = false;
    pages.forEachSet([&](uint32_t page) {
        if (owned)
            return;
        for (const GsSurface *candidate : m_pageSurfaces[page]) {
            if (candidate->depth || candidate->gpuDirty.empty())
                continue;
            if ((candidate->ownedPages & pages).any()) {
                owned = true;
                return;
            }
        }
    });
    return owned;
}

bool GsTargetCache::resolve(const GsPageSet &pages, std::string &error) {
    ++m_mutationEpoch;
    // Native CT32 surfaces track ownership per whole page, so a read of one
    // page only needs that page's cell downloaded. Reading back the whole
    // dirty bounding box (tens of pages for a small copy into a big buffer)
    // was the bulk of the title screen's per-sprite palette feedback cost.
    struct PartialResolve {
        GsSurface *surface;
        GsPageSet owned;
        GsRegion region;
    };
    std::vector<PartialResolve> partials;
    std::vector<GsSurface *> surfaces;
    for (auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (surface.depth || surface.gpuDirty.empty())
            continue;
        if ((surface.ownedPages & pages).none())
            continue;
        if (nativeCt32(surface)) {
            const GsPageSet owned = pages & surface.ownedPages;
            GsRegion wanted = regionForPages(surface, owned);
            wanted.x0 = std::max(wanted.x0, surface.gpuDirty.x0);
            wanted.y0 = std::max(wanted.y0, surface.gpuDirty.y0);
            wanted.x1 = std::min(wanted.x1, surface.gpuDirty.x1);
            wanted.y1 = std::min(wanted.y1, surface.gpuDirty.y1);
            if (wanted.empty() || owned.none())
                continue;
            partials.push_back({&surface, owned, wanted});
            continue;
        }
        // Only the part the caller is about to read, intersected with the part
        // the GPU actually owns.
        const GsRegion wanted = regionForPages(surface, pages);
        if (!wanted.intersects(surface.gpuDirty))
            continue;
        surfaces.push_back(&surface);
    }
    for (const PartialResolve &request : partials) {
        GsSurface &surface = *request.surface;
        ++m_stats.partialResolves;
        m_stats.partialResolvePixels +=
            static_cast<uint64_t>(request.region.width()) * request.region.height();
        if (!resolveRegion(surface, request.region, error))
            return false;
        // The pages just written back are local-memory authoritative now.
        surface.ownedPages &= ~request.owned;
        if (surface.ownedPages.none()) {
            surface.ownedPages.reset();
            surface.gpuDirty.clear();
        } else {
            surface.gpuDirty = regionForPages(surface, surface.ownedPages);
        }
    }
    if (!surfaces.empty())
        return resolveSurfaces(surfaces, error);
    return true;
}

bool GsTargetCache::resolveAll(std::string &error) {
    std::vector<GsSurface *> surfaces;
    for (auto &candidate : m_surfaces) {
        GsSurface &surface = *candidate;
        if (surface.depth || surface.gpuDirty.empty())
            continue;
        surfaces.push_back(&surface);
    }
    return resolveSurfaces(surfaces, error);
}

bool GsTargetCache::resolveForHostWrite(const GsPageSet &pages, std::string &error,
                                        const GsPageSet &covered) {
    ++m_mutationEpoch;
    std::vector<GsSurface *> surfaces;
    for (auto &candidate : m_surfaces) {
        auto &surface = *candidate;
        if (surface.depth || surface.gpuDirty.empty() || (surface.pages & pages).none())
            continue;
        // Whole CT32 pages refresh page by page, never over a page the GPU
        // still owns, so only the owned pages the write lands in part of
        // need their contents in local memory: it replaces the rest of
        // what it touches. At a scale above 1 a resolve is a full stall and
        // a downsample, and TOL reuses target memory for texture uploads.
        if (nativeCt32(surface, true) && surface.height % 32u == 0u) {
            const GsPageSet partial = pages & ~covered & surface.ownedPages;
            if (partial.none())
                continue;
            GsRegion region = regionForPages(surface, partial);
            region.x0 = std::max(region.x0, surface.gpuDirty.x0);
            region.y0 = std::max(region.y0, surface.gpuDirty.y0);
            region.x1 = std::min(region.x1, surface.gpuDirty.x1);
            region.y1 = std::min(region.y1, surface.gpuDirty.y1);
            if (!region.empty()) {
                ++m_stats.hostWriteResolves;
                m_stats.hostWriteResolvePixels +=
                    static_cast<uint64_t>(region.width()) * region.height();
                if (!resolveRegion(surface, region, error))
                    return false;
            }
            // Local memory now holds them, and the write is about to change
            // them there: hand them over, so the next write to the same pages
            // does not stall on another readback.
            surface.ownedPages &= ~partial;
            surface.needsUpload.merge(regionForPages(surface, partial));
            if (surface.uploadPagesValid && surface.pageUploadCapable())
                surface.uploadPages |= (partial & surface.pages);
            if (surface.ownedPages.none()) {
                surface.gpuDirty.clear();
                surface.ownedPages.reset();
            }
            continue;
        }
        // Include earlier CPU writes: two disjoint invalidations can merge
        // across a GPU-owned middle even when neither alone touches it.
        GsRegion upload = surface.needsUpload;
        upload.merge(regionForPages(surface, pages));
        if (upload.intersects(surface.gpuDirty))
            surfaces.push_back(&surface);
    }
    return resolveSurfaces(surfaces, error);
}

bool GsTargetCache::resolveSurfaces(const std::vector<GsSurface *> &surfaces,
                                    std::string &error) {
    if (surfaces.empty())
        return true;
    if (m_gpuSync && !m_gpuSync())
        return false;
    m_stats.fullResolves += surfaces.size();
    if (!flushPendingCopies(error))
        return false;
    for (auto *surface : surfaces)
        if (!applyCpuPatches(*surface, error)) return false;
    uint64_t bytes = 0u;
    bool canBatch = surfaces.size() > 1u;
    for (const auto *surface : surfaces) {
        canBatch = canBatch && surface->scale == 1u;
        bytes += (uint64_t(surface->gpuDirty.width()) * surface->gpuDirty.height() * 4u + 255u) & ~uint64_t(255u);
    }
    if (!canBatch || bytes > 16u * 1024u * 1024u) {
        for (auto *surface : surfaces)
            if (!resolveSurface(*surface, error)) return false;
        return true;
    }
    if (traceEnabled())
        std::fprintf(stderr, "[target] resolve-batch surfaces=%zu bytes=%llu\n",
                     surfaces.size(), static_cast<unsigned long long>(bytes));

    SDL_GPUDevice *device = m_device.handle();
    SDL_GPUTransferBufferCreateInfo info{};
    info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    info.size = static_cast<uint32_t>(bytes);
    SDL_GPUTransferBuffer *download = SDL_CreateGPUTransferBuffer(device, &info);
    if (!download) {
        error = std::string("SDL_CreateGPUTransferBuffer(resolve batch): ") + SDL_GetError();
        return false;
    }
    auto release = [&]() { SDL_ReleaseGPUTransferBuffer(device, download); };
    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(resolve batch): ") + SDL_GetError();
        release();
        return false;
    }
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        error = std::string("SDL_BeginGPUCopyPass(resolve batch): ") + SDL_GetError();
        SDL_CancelGPUCommandBuffer(commands);
        release();
        return false;
    }
    uint32_t offset = 0u;
    for (auto *surface : surfaces) {
        const auto region = surface->gpuDirty;
        SDL_GPUTextureRegion source{};
        source.texture = surface->texture;
        source.x = region.x0;
        source.y = region.y0;
        source.w = region.width();
        source.h = region.height();
        source.d = 1u;
        SDL_GPUTextureTransferInfo destination{};
        destination.transfer_buffer = download;
        destination.offset = offset;
        destination.pixels_per_row = source.w;
        destination.rows_per_layer = source.h;
        SDL_DownloadFromGPUTexture(copy, &source, &destination);
        offset += (source.w * source.h * 4u + 255u) & ~255u;
    }
    SDL_EndGPUCopyPass(copy);
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    if (!fence) {
        error = std::string("SDL_SubmitGPUCommandBufferAndAcquireFence(resolve batch): ") + SDL_GetError();
        release();
        return false;
    }
    SDL_GPUFence *fences[] = {fence};
    const bool waited = SDL_WaitForGPUFences(device, true, fences, 1u);
    SDL_ReleaseGPUFence(device, fence);
    if (!waited) {
        error = std::string("SDL_WaitForGPUFences(resolve batch): ") + SDL_GetError();
        release();
        return false;
    }
    const auto *mapped = static_cast<const uint8_t *>(SDL_MapGPUTransferBuffer(device, download, false));
    if (!mapped) {
        error = std::string("SDL_MapGPUTransferBuffer(resolve batch): ") + SDL_GetError();
        release();
        return false;
    }
    // The textures are independent; preserve the original VRAM writeback order.
    offset = 0u;
    for (auto *surface : surfaces) {
        const auto region = surface->gpuDirty;
        writeResolved(*surface, region, mapped + offset);
        offset += (region.width() * region.height() * 4u + 255u) & ~255u;
    }
    SDL_UnmapGPUTransferBuffer(device, download);
    release();
    return true;
}

bool GsTargetCache::resolveSurface(GsSurface &surface, std::string &error) {
    const auto resolveStart = std::chrono::steady_clock::now();
    struct ResolveTimer {
        GsTargetCacheStats &stats;
        std::chrono::steady_clock::time_point start;
        ~ResolveTimer() {
            stats.resolveNanos += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start).count());
        }
    } resolveTimer{m_stats, resolveStart};
    if (surface.gpuDirty.empty())
        return true;
    return resolveRegion(surface, surface.gpuDirty, error);
}

bool GsTargetCache::resolveRegion(GsSurface &surface, GsRegion region,
                                  std::string &error) {
    const auto resolveStart = std::chrono::steady_clock::now();
    struct ResolveTimer {
        GsTargetCacheStats &stats;
        std::chrono::steady_clock::time_point start;
        ~ResolveTimer() {
            stats.resolveNanos += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start).count());
        }
    } resolveTimer{m_stats, resolveStart};
    ++m_mutationEpoch;
    if (region.empty())
        return true;
    if (m_gpuSync && !m_gpuSync())
        return false;
    if (!applyCpuPatches(surface, error))
        return false;
    if (!downloadScaled(surface, region, m_staging, error))
        return false;
    writeResolved(surface, region, m_staging.data());
    return true;
}

void GsTargetCache::writeResolved(GsSurface &surface, GsRegion region,
                                  const uint8_t *pixels) {
    if (traceEnabled()) {
        uint64_t nonBlack = 0u;
        const size_t bytes = size_t(region.width()) * region.height() * 4u;
        for (size_t i = 0u; i < bytes; i += 4u) {
            if (pixels[i] != 0u || pixels[i + 1u] != 0u || pixels[i + 2u] != 0u)
                ++nonBlack;
        }
        traceSurface("resolve", surface, nonBlack);
    }

    const uint32_t regionWidth = region.width();
    GsPageSet resolvedPages;
    gsMarkPages(resolvedPages, surface.base, surface.bufferWidth, surface.psm,
                region.width(), region.height(), region.x0, region.y0);
    // TOL_WATCH_PAGE: a resolve writes a GPU texture back over local memory. If
    // that page was just written by a transfer, this is the overwrite.
    if (watch::active()) {
        char detail[224];
        std::snprintf(detail, sizeof(detail),
                      "base=%u fbw=%u psm=%u region=[%u,%u..%u,%u] owned=%zu gpuDirty=[%u,%u..%u,%u] "
                      "dirtyEmpty=%d",
                      surface.base, surface.bufferWidth, surface.psm, region.x0, region.y0, region.x1,
                      region.y1, static_cast<size_t>(surface.ownedPages.count()), surface.gpuDirty.x0,
                      surface.gpuDirty.y0, surface.gpuDirty.x1, surface.gpuDirty.y1,
                      surface.gpuDirty.empty() ? 1 : 0);
        watch::report("resolve", resolvedPages, true, detail);
    }
    if (surface.psm == GS_PSM_CT32 && (resolvedPages & ~surface.ownedPages).none()) {
        GSMem::WriteRunCT32(m_vram.data(), surface.base, surface.bufferWidth,
                            region.x0, region.x1, region.x0, region.y0,
                            pixels, regionWidth * region.height());
    } else {
        for (uint32_t y = region.y0; y < region.y1; ++y) {
            const uint8_t *row =
                pixels + static_cast<size_t>(y - region.y0) * regionWidth * 4u;
            for (uint32_t x = region.x0; x < region.x1; ++x) {
                if (surface.psm == GS_PSM_CT32) {
                    const uint32_t page = (GSPSMCT32::addrPSMCT32(surface.base,
                        surface.bufferWidth, x, y) >> 13u) % kGsPageCount;
                    if (!surface.ownedPages.test(page)) continue;
                }
                m_vram.write(surface.psm, surface.base, surface.bufferWidth, x, y,
                             packColorToPsm(surface.psm, row + (x - region.x0) * 4u));
            }
        }
    }

    if (region.contains(surface.gpuDirty)) {
        surface.gpuDirty.clear();
        surface.ownedPages.reset();
    }
    if (surface.psm == GS_PSM_CT32 && surface.scale == 1u) {
        // The GPU content just landed in local memory, so the exact 8x8-word
        // blocks it covered are CPU-current at this page generation. Without
        // this, markReadPagesCt32 keeps asking for a resolve of the same
        // untouched palette/texel words on every acquire.
        const uint32_t bx0 = (region.x0 + 7u) & ~7u;
        const uint32_t by0 = (region.y0 + 7u) & ~7u;
        const uint32_t bx1 = region.x1 & ~7u;
        const uint32_t by1 = region.y1 & ~7u;
        for (uint32_t by = by0; by < by1; by += 8u) {
            for (uint32_t bx = bx0; bx < bx1; bx += 8u) {
                const uint32_t block =
                    (GSPSMCT32::addrPSMCT32(surface.base, surface.bufferWidth, bx, by) >> 8u) &
                    0x3fffu;
                const uint32_t page = block >> 5u;
                m_cpuWords[block] = {m_pageGeneration[page], ~uint64_t{0}};
            }
        }
    }
    ++m_stats.colorResolves;
    m_stats.resolvedPixels += static_cast<uint64_t>(regionWidth) * region.height();
}

bool GsTargetCache::refresh(GsSurface &surface, std::string &error, SDL_GPUCommandBuffer *commands) {
    ++m_mutationEpoch;
    // TOL_TRACE_GSFRAME=1: is the VRAM -> texture upload ever invoked for the surface the presenter reads?
    // The presenter only downloads the texture when needsUpload is empty, so an un-drained surface pins the
    // display path to local memory on every frame.
    static const bool traceRefresh = tol::env::present("TOL_TRACE_GSFRAME");
    if (traceRefresh) {
        static uint32_t sRefresh = 0u;
        ++sRefresh;
        if (sRefresh <= 10u || (sRefresh % 100u) == 0u)
            std::fprintf(stderr,
                         "[gsrefresh] #%u ENTER base=%u psm=%u needsUpload=[%u,%u..%u,%u] empty=%d depth=%d "
                         "owned=%d\n",
                         sRefresh, surface.base, surface.psm, surface.needsUpload.x0, surface.needsUpload.y0,
                         surface.needsUpload.x1, surface.needsUpload.y1, surface.needsUpload.empty() ? 1 : 0,
                         surface.depth ? 1 : 0, surface.ownedPages.any() ? 1 : 0);
    }
    if (!applyCpuPatches(surface, error, commands, commands != nullptr))
        return false;
    if (surface.needsUpload.empty())
        return true;
    const GsRegion region = surface.needsUpload;
    if (surface.depth) {
        surface.clearNeedsUpload();
        return true;
    }

    const bool preciseUpload = surface.uploadPagesValid && surface.pageUploadCapable();
    if (surface.psm == GS_PSM_CT32 &&
        (surface.base & 31u) == 0u && surface.width == surface.bufferWidth * 64u &&
        (surface.ownedPages.any() || preciseUpload)) {
        for (uint32_t row = 0u; row < (surface.height + 31u) / 32u; ++row) {
            for (uint32_t column = 0u; column < surface.bufferWidth; ++column) {
                const uint32_t page = ((surface.base >> 5u) + row * surface.bufferWidth + column) % kGsPageCount;
                if (surface.ownedPages.test(page)) continue;
                if (preciseUpload && !surface.uploadPages.test(page)) continue;
                GsRegion cell{std::max(column * 64u, region.x0), std::max(row * 32u, region.y0),
                              std::min((column + 1u) * 64u, region.x1),
                              std::min((row + 1u) * 32u, region.y1)};
                if (!preciseUpload) {
                    if (cell.empty()) continue;
                } else {
                    cell = {column * 64u, row * 32u, std::min((column + 1u) * 64u, surface.width),
                            std::min((row + 1u) * 32u, surface.height)};
                }
                addCpuPatch(surface, cell);
                m_stats.refreshPatchPixels += static_cast<uint64_t>(cell.width()) * cell.height();
            }
        }
        if (!applyCpuPatches(surface, error, commands, commands != nullptr)) return false;
        surface.clearNeedsUpload();
        surface.undefined = false;
        return true;
    }

    const uint32_t regionWidth = region.width();
    const uint32_t regionHeight = region.height();
    m_staging.resize(static_cast<size_t>(regionWidth) * regionHeight * 4u);
    for (uint32_t y = region.y0; y < region.y1; ++y) {
        uint8_t *row =
            m_staging.data() + static_cast<size_t>(y - region.y0) * regionWidth * 4u;
        if (surface.psm == GS_PSM_CT32 || surface.psm == GS_PSM_CT24) {
            gsReadRowCT32(m_vram.data(), surface.base, surface.bufferWidth,
                          region.x0, y, regionWidth, row);
            if (surface.psm == GS_PSM_CT24) {
                for (uint32_t x = 0; x < regionWidth; ++x)
                    row[x * 4u + 3u] = 0u;
            }
            continue;
        }
        for (uint32_t x = region.x0; x < region.x1; ++x) {
            const uint32_t value =
                m_vram.read(surface.psm, surface.base, surface.bufferWidth, x, y);
            unpackPsmToColor(surface.psm, value, row + (x - region.x0) * 4u);
        }
    }

    if (traceEnabled())
        traceSurface("refresh", surface, static_cast<uint64_t>(regionWidth) * regionHeight);

    if (!uploadNative(surface, region, m_staging, error))
        return false;
    surface.clearNeedsUpload();
    surface.undefined = false;
    ++m_stats.colorRefreshes;
    m_stats.refreshedPixels += static_cast<uint64_t>(regionWidth) * regionHeight;
    return true;
}

bool GsTargetCache::prepareColorView(GsSurface &surface, std::string &error) {
    std::vector<GsSurface *> surfaces;
    for (auto &candidate : m_surfaces) {
        GsSurface &other = *candidate;
        if (&other == &surface || other.depth || other.gpuDirty.empty() ||
            (other.ownedPages & surface.pages).none())
            continue;
        surfaces.push_back(&other);
    }
    if (surfaces.empty())
        return true;
    if (surfaces.size() == 1u && surface.gpuDirty.empty()) {
        GsSurface &source = *surfaces.front();
        const bool to16 = source.psm == GS_PSM_CT32 && surface.psm == GS_PSM_CT16;
        const bool to32 = source.psm == GS_PSM_CT16 && surface.psm == GS_PSM_CT32;
        const uint32_t height32 = to16 ? source.height : surface.height;
        const uint32_t height16 = to16 ? surface.height : source.height;
        if ((to16 || to32) && source.scale == surface.scale &&
            source.base == surface.base && (source.base & 31u) == 0u &&
            source.bufferWidth == surface.bufferWidth && source.width == surface.width &&
            source.width == source.bufferWidth * 64u && height32 % 32u == 0u &&
            height16 == height32 * 2u && source.pages == surface.pages &&
            source.pages.count() == source.bufferWidth * (height32 / 32u) &&
            source.needsUpload.empty() && !source.undefined) {
            // The complete texture is authoritative: GPU-owned pixels plus
            // unchanged pixels imported from VRAM. Reinterpret those same GS
            // bytes and move ownership, so later resolves cannot write an old
            // view over the new format's draws. Mixed owners retain readback.
            if (m_gpuSync && !m_gpuSync()) return false;
            if (!applyCpuPatches(source, error) ||
                !m_device.reinterpretColor(source.texture, surface.texture,
                                           surface.width, surface.height, to16, surface.scale, error))
                return false;
            source.gpuDirty.clear();
            source.ownedPages.reset();
            surface.pageVersion = source.pageVersion;
            surface.dateSnapshotValid = false;
            clearDateDirty(surface);
            surface.clearNeedsUpload();
            markDrawn(surface, surface.wholeRegion());
            traceSurface("reinterpret", surface, source.psm);
            return true;
        }
    }
    // Whole CT32 pages at the surface's own scale: GPU page copies between
    // them keep an upscaled target's detail, where a resolve would bring it
    // down to native and stall for the readback.
    auto nativePages = [&surface](const GsSurface &s) {
        return isNativeColorPages(s, surface.scale);
    };
    if (!surfaces.empty() && nativePages(surface) &&
        std::all_of(surfaces.begin(), surfaces.end(), [&](const GsSurface *s) {
            return nativePages(*s) && !s->undefined;
        })) {
        return importColorPages(surface, surfaces, error);
    }
    if (!resolveSurfaces(surfaces, error))
        return false;
    for (auto *other : surfaces) {
        surface.needsUpload.merge(regionForPages(surface, other->pages));
        if (surface.uploadPagesValid && surface.pageUploadCapable())
            surface.uploadPages |= (other->pages & surface.pages);
    }
    return true;
}

bool GsTargetCache::canDeferColorPrepare(const GsSurface &surface) const {
    if (!isNativeColorPages(surface, surface.scale) || !surface.needsUpload.empty() ||
        surface.uploadPages.any() || !surface.uploadPagesValid ||
        !surface.pageUploadCapable())
        return false;
    for (const auto &candidate : m_surfaces) {
        const GsSurface &other = *candidate;
        if (&other == &surface || other.depth || (other.pages & surface.pages).none())
            continue;
        if (!isNativeColorPages(other, surface.scale))
            return false;
    }
    return true;
}
bool GsTargetCache::prepareColorViewDeferred(GsSurface &surface, std::string &error,
                                             SDL_GPUCommandBuffer *commands) {
    std::vector<GsSurface *> surfaces;
    for (auto &candidate : m_surfaces) {
        GsSurface &other = *candidate;
        if (&other == &surface || other.depth || other.gpuDirty.empty() ||
            (other.ownedPages & surface.pages).none())
            continue;
        surfaces.push_back(&other);
    }
    if (!isNativeColorPages(surface, surface.scale) || !surface.uploadPagesValid ||
        !surface.pageUploadCapable()) {
        error = "deferred colour view import needs local memory";
        return false;
    }
    GsPageSet gpuPages = surface.ownedPages;
    for (GsSurface *source : surfaces) {
        if (!isNativeColorPages(*source, surface.scale) || source->undefined) {
            error = "deferred colour view import has an unsupported source";
            return false;
        }
        gpuPages |= source->ownedPages;
    }
    for (uint32_t row = 0u; row < surface.height / 32u; ++row) {
        for (uint32_t column = 0u; column < surface.bufferWidth; ++column) {
            const uint32_t page =
                ((surface.base >> 5u) + row * surface.bufferWidth + column) % kGsPageCount;
            if (gpuPages.test(page) || !surface.uploadPages.test(page))
                continue;
            error = "deferred colour view import needs a CPU upload";
            return false;
        }
    }
    return importColorPages(surface, surfaces, error, commands);
}

bool GsTargetCache::lazyPageSyncCapable(const GsSurface &surface) const {
    return m_lazyPagesAvailable && !surface.depth &&
           isNativeColorPages(surface, surface.scale) && surface.pageUploadCapable();
}

bool GsTargetCache::needsPageSync(const GsSurface &surface, const GsPageSet &pages) const {
    const GsPageSet needed = pages & surface.pages;
    if (needed.none())
        return false;
    return !surface.cpuPatches.empty() || (needed & ~surface.ownedPages).any();
}

bool GsTargetCache::syncSurfacePages(GsSurface &surface, const GsPageSet &pages,
                                     std::string &error, SDL_GPUCommandBuffer *commands,
                                     bool recordCopies) {
    if (commands == nullptr) {
        error = "page sync needs a command buffer";
        return false;
    }
    if (!lazyPageSyncCapable(surface))
        return false;
    const GsPageSet needed = pages & surface.pages;
    if (!surface.cpuPatches.empty()) {
        if (!applyCpuPatches(surface, error, commands, true))
            return false;
        if (needed.none())
            return true;
    }
    if (needed.none() || (needed & ~surface.ownedPages).none())
        return true;

    ensurePageIndex();
    // An aliasing view may itself carry queued CPU patches. Upload those into
    // its texture before copying a page out of it: otherwise this copy would
    // capture pre-write pixels, and the later patch on the source would then
    // be overwritten by the stale destination on its next sync.
    for (auto &candidate : m_surfaces) {
        GsSurface &source = *candidate;
        if (&source == &surface || source.depth || source.cpuPatches.empty())
            continue;
        if ((source.ownedPages & needed).none() || (source.pages & needed).none())
            continue;
        if (!applyCpuPatches(source, error, commands, true))
            return false;
    }
    ++m_mutationEpoch;
    const uint32_t scale = std::max(surface.scale, 1u);
    const uint32_t surfaceBase = surface.base >> 5u;
    const uint32_t surfaceRows = (surface.height + 31u) / 32u;
    const uint32_t surfaceCells = surfaceRows * surface.bufferWidth;
    auto cellFor = [&](uint32_t page) -> GsRegion {
        const uint32_t relative = (page + kGsPageCount - surfaceBase) % kGsPageCount;
        const uint32_t row = relative / surface.bufferWidth;
        const uint32_t column = relative % surface.bufferWidth;
        const uint32_t x0 = column * 64u;
        const uint32_t y0 = row * 32u;
        return {x0, y0, std::min(x0 + 64u, surface.width),
                std::min(y0 + 32u, surface.height)};
    };

    struct Group {
        GsSurface *source = nullptr;
        std::vector<uint32_t> pages;
    };
    size_t groupCount = 0u;
    auto addGroupPage = [&](GsSurface *source, uint32_t page) {
        for (size_t gi = 0u; gi < groupCount; ++gi) {
            if (m_syncGroups[gi].source == source) {
                m_syncGroups[gi].pages.push_back(page);
                return;
            }
        }
        if (groupCount == m_syncGroups.size())
            m_syncGroups.emplace_back();
        SyncGroup &group = m_syncGroups[groupCount++];
        group.source = source;
        group.pages.clear();
        group.pages.push_back(page);
    };
    size_t touchedCount = 0u;
    auto addTouched = [&](GsSurface *source) {
        for (size_t i = 0u; i < touchedCount; ++i)
            if (m_syncTouched[i] == source)
                return;
        if (touchedCount == m_syncTouched.size())
            m_syncTouched.push_back(source);
        else
            m_syncTouched[touchedCount] = source;
        ++touchedCount;
    };
    m_syncCpuPages.clear();
    needed.forEachSet([&](uint32_t page) {
        if (surface.ownedPages.test(page))
            return;
        GsSurface *source = nullptr;
        GsSurface *cached = m_pageLatestOwner[page];
        if (cached != nullptr && cached != &surface && !cached->depth &&
            m_pageOwnerGen[page] == m_pageGeneration[page] &&
            cached->ownedPages.test(page) &&
            cached->pageVersion[page] == m_pageOwnerVersion[page] &&
            cached->scale == surface.scale && isNativeColorPages(*cached, cached->scale)) {
            source = cached;
        } else {
            for (GsSurface *candidate : m_pageSurfaces[page]) {
                GsSurface &cand = *candidate;
                if (&cand == &surface || cand.depth || !cand.ownedPages.test(page))
                    continue;
                if (cand.scale != surface.scale || !isNativeColorPages(cand, cand.scale))
                    continue;
                if (!source || cand.pageVersion[page] > source->pageVersion[page])
                    source = &cand;
            }
            m_pageLatestOwner[page] = source;
            m_pageOwnerVersion[page] = source != nullptr ? source->pageVersion[page] : 0u;
            m_pageOwnerGen[page] = m_pageGeneration[page];
        }
        const GsRegion cell = cellFor(page);
        if (source) {
            const bool sameVersion =
                surface.pageVersion[page] != 0u &&
                surface.pageVersion[page] == source->pageVersion[page];
            if (!sameVersion)
                addGroupPage(source, page);
            source->ownedPages.reset(page);
            addTouched(source);
            surface.ownedPages.set(page);
            surface.uploadPages.reset(page);
            surface.pageVersion[page] = source->pageVersion[page];
            surface.gpuDirty.merge(cell);
            // The destination now carries the newest copy of this page.
            if (surface.scale == source->scale) {
                m_pageLatestOwner[page] = &surface;
                m_pageOwnerVersion[page] = surface.pageVersion[page];
                m_pageOwnerGen[page] = m_pageGeneration[page];
            }
        } else {
            m_syncCpuPages.push_back(page);
        }
    });
    for (size_t ti = 0u; ti < touchedCount; ++ti) {
        GsSurface *source = m_syncTouched[ti];
        if (source->ownedPages.none())
            source->gpuDirty.clear();
        else
            source->gpuDirty = regionForPages(*source, source->ownedPages);
    }

    for (size_t gi = 0u; gi < groupCount; ++gi) {
        SyncGroup &group = m_syncGroups[gi];
        GsSurface &source = *group.source;
        std::sort(group.pages.begin(), group.pages.end());
        const uint32_t sourceBase = source.base >> 5u;
        const uint32_t sourceCells =
            ((source.height + 31u) / 32u) * source.bufferWidth;
        for (size_t i = 0u; i < group.pages.size();) {
            const uint32_t firstPage = group.pages[i];
            const uint32_t srcStart =
                (firstPage + kGsPageCount - sourceBase) % kGsPageCount;
            const uint32_t dstStart =
                (firstPage + kGsPageCount - surfaceBase) % kGsPageCount;
            size_t run = 1u;
            while (i + run < group.pages.size() &&
                   group.pages[i + run] == firstPage + run &&
                   srcStart + run < sourceCells && dstStart + run < surfaceCells &&
                   (srcStart + run) % source.bufferWidth != 0u &&
                   (dstStart + run) % surface.bufferWidth != 0u &&
                   srcStart + run < kGsPageCount && dstStart + run < kGsPageCount) {
                ++run;
            }
            PendingCopy pending{};
            pending.source = source.texture;
            pending.target = surface.texture;
            pending.srcX = (srcStart % source.bufferWidth) * 64u * scale;
            pending.srcY = (srcStart / source.bufferWidth) * 32u * scale;
            pending.dstX = (dstStart % surface.bufferWidth) * 64u * scale;
            pending.dstY = (dstStart / surface.bufferWidth) * 32u * scale;
            pending.w = 64u * scale * static_cast<uint32_t>(run);
            pending.h = 32u * scale;
            for (size_t k = 0u; k < run; ++k) {
                const uint32_t page = group.pages[i + k];
                pending.pages.set(page);
                surface.pageVersion[page] = source.pageVersion[page];
            }
            clearUploadedPages(surface, pending.pages);
            const uint32_t dstCellX = dstStart % surface.bufferWidth;
            const uint32_t dstCellY = dstStart / surface.bufferWidth;
            const GsRegion dstRegion{
                dstCellX * 64u, dstCellY * 32u,
                std::min((dstCellX + static_cast<uint32_t>(run)) * 64u, surface.width),
                std::min((dstCellY + 1u) * 32u, surface.height)};
            markDateDirtyCells(surface, dstRegion);
            m_pendingCopies.push_back(pending);
            ++m_stats.pendingCopyCalls;
            m_stats.pendingCopyPixels +=
                static_cast<uint64_t>(pending.w) * pending.h;
            i += run;
        }
    }

    if (!m_syncCpuPages.empty()) {
        for (uint32_t page : m_syncCpuPages)
            addCpuPatch(surface, cellFor(page));
        if (!applyCpuPatches(surface, error, commands, true))
            return false;
        for (uint32_t page : m_syncCpuPages) {
            const GsRegion cell = cellFor(page);
            surface.ownedPages.set(page);
            surface.uploadPages.reset(page);
            surface.gpuDirty.merge(cell);
            GsPageSet one;
            one.set(page);
            clearUploadedPages(surface, one);
        }
    }
    if (surface.ownedPages.any())
        surface.undefined = false;
    if (recordCopies && !m_pendingCopies.empty()) {
        if (!recordPendingCopies(commands, error))
            return false;
    }
    return true;
}

bool GsTargetCache::importColorPages(GsSurface &surface,
                                    const std::vector<GsSurface *> &sources,
                                    std::string &error, SDL_GPUCommandBuffer *commands) {
    const auto importStart = std::chrono::steady_clock::now();
    struct ImportTimer {
        GsTargetCacheStats &stats;
        std::chrono::steady_clock::time_point start;
        ~ImportTimer() {
            stats.importNanos += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start).count());
        }
    } importTimer{m_stats, importStart};
    ++m_mutationEpoch;
    ++m_stats.importCalls;
    if (!applyCpuPatches(surface, error, commands, true)) return false;
    GsPageSet gpuPages = surface.ownedPages;
    for (auto *source : sources) {
        if (!applyCpuPatches(*source, error, commands, true)) return false;
        gpuPages |= source->ownedPages;
    }
    // Import CPU pages around the GPU-owned pages, then fill those holes with
    // GPU copies. A bounding upload would silently overwrite resident data.
    const bool preciseUpload = surface.uploadPagesValid && surface.pageUploadCapable();
    for (uint32_t row = 0u; row < surface.height / 32u; ++row) {
        for (uint32_t column = 0u; column < surface.bufferWidth; ++column) {
            const uint32_t page = ((surface.base >> 5u) + row * surface.bufferWidth + column) % kGsPageCount;
            if (gpuPages.test(page)) continue;
            if (preciseUpload && !surface.uploadPages.test(page)) continue;
            GsRegion region{column * 64u, row * 32u, (column + 1u) * 64u, (row + 1u) * 32u};
            if (!preciseUpload) {
                ++m_stats.importNonPrecise;
                region.x0 = std::max(region.x0, surface.needsUpload.x0);
                region.y0 = std::max(region.y0, surface.needsUpload.y0);
                region.x1 = std::min(region.x1, surface.needsUpload.x1);
                region.y1 = std::min(region.y1, surface.needsUpload.y1);
            }
            addCpuPatch(surface, region);
            m_stats.importPatchPixels += static_cast<uint64_t>(region.width()) * region.height();
        }
    }
    if (!applyCpuPatches(surface, error, commands, true)) return false;
    for (auto *source : sources) {
        const GsPageSet shared = source->ownedPages & surface.pages;
        const uint32_t sourceBase = source->base >> 5u;
        const uint32_t surfaceBase = surface.base >> 5u;
        const uint32_t scale = std::max(surface.scale, 1u);
        const uint32_t sourceRows = (source->height + 31u) / 32u;
        const uint32_t surfaceRows = (surface.height + 31u) / 32u;
        const uint32_t sourceCells = sourceRows * source->bufferWidth;
        const uint32_t surfaceCells = surfaceRows * surface.bufferWidth;
        std::vector<uint32_t> copyPages;
        shared.forEachSet([&](uint32_t page) {
            if (source->pageVersion[page] > surface.pageVersion[page] ||
                surface.pageVersion[page] == 0u)
                copyPages.push_back(page);
        });
        // Pages contiguous in physical memory are also contiguous cells in both
        // views when neither crosses a row boundary; copy each run in one call.
        for (size_t i = 0u; i < copyPages.size();) {
            const uint32_t firstPage = copyPages[i];
            const uint32_t srcStart = (firstPage + kGsPageCount - sourceBase) % kGsPageCount;
            const uint32_t dstStart = (firstPage + kGsPageCount - surfaceBase) % kGsPageCount;
            size_t run = 1u;
            while (i + run < copyPages.size() && copyPages[i + run] == firstPage + run &&
                   srcStart + run < sourceCells && dstStart + run < surfaceCells &&
                   (srcStart + run) % source->bufferWidth != 0u &&
                   (dstStart + run) % surface.bufferWidth != 0u &&
                   srcStart + run < kGsPageCount && dstStart + run < kGsPageCount) {
                ++run;
            }
            PendingCopy pending{};
            pending.source = source->texture;
            pending.target = surface.texture;
            pending.srcX = (srcStart % source->bufferWidth) * 64u * scale;
            pending.srcY = (srcStart / source->bufferWidth) * 32u * scale;
            pending.dstX = (dstStart % surface.bufferWidth) * 64u * scale;
            pending.dstY = (dstStart / surface.bufferWidth) * 32u * scale;
            pending.w = 64u * scale * static_cast<uint32_t>(run);
            pending.h = 32u * scale;
            for (size_t k = 0u; k < run; ++k) {
                const uint32_t page = copyPages[i + k];
                pending.pages.set(page);
                surface.pageVersion[page] = source->pageVersion[page];
            }
            markDateDirtyCells(surface,
                                {pending.dstX, pending.dstY, pending.dstX + pending.w,
                                 pending.dstY + pending.h});
            m_pendingCopies.push_back(pending);
            ++m_stats.pendingCopyCalls;
            m_stats.pendingCopyPixels += static_cast<uint64_t>(pending.w) * pending.h;
            i += run;
        }
    }
    for (auto *source : sources) {
        const GsPageSet shared = source->ownedPages & surface.pages;
        surface.ownedPages |= shared;
        surface.gpuDirty.merge(regionForPages(surface, shared));
        source->ownedPages &= ~shared;
        if (source->ownedPages.none()) {
            source->gpuDirty.clear();
        } else {
            const auto remaining = regionForPages(*source, source->ownedPages);
            source->gpuDirty.x0 = std::max(source->gpuDirty.x0, remaining.x0);
            source->gpuDirty.y0 = std::max(source->gpuDirty.y0, remaining.y0);
            source->gpuDirty.x1 = std::min(source->gpuDirty.x1, remaining.x1);
            source->gpuDirty.y1 = std::min(source->gpuDirty.y1, remaining.y1);
        }
        traceSurface("page-import", surface, shared.count());
    }
    surface.clearNeedsUpload();
    surface.undefined = false;
    return true;
}

bool GsTargetCache::download(GsSurface &surface,
                             std::vector<uint8_t> &out,
                             std::string &error) {
    if (m_gpuSync && !m_gpuSync())
        return false;
    if (!flushPendingCopies(error) || !applyCpuPatches(surface, error))
        return false;
    return m_device.downloadTexture(surface.texture, surface.width * surface.scale,
                                    surface.height * surface.scale, out, error);
}

// Reads one region of a surface back at GS resolution, as tightly packed RGBA8
// rows of region.width() pixels.
//
// At scale 1 the region comes straight out of the surface. Above it, the region
// is point-sampled down through a staging texture first, because local memory
// has nowhere to put the extra samples.
bool GsTargetCache::downloadScaled(GsSurface &surface,
                                   const GsRegion &region,
                                   std::vector<uint8_t> &out,
                                   std::string &error) {
    SDL_GPUDevice *device = m_device.handle();
    if (!device || !surface.texture || region.empty()) {
        error = "render target has no texture to resolve";
        return false;
    }
    if (!flushPendingCopies(error))
        return false;

    const uint32_t width = region.width();
    const uint32_t height = region.height();
    const size_t bytes = static_cast<size_t>(width) * height * 4u;
    out.resize(bytes);

    SDL_GPUTexture *native = surface.texture;
    SDL_GPUTexture *staging = nullptr;
    uint32_t sourceX = region.x0;
    uint32_t sourceY = region.y0;

    if (surface.scale != 1u) {
        SDL_GPUTextureCreateInfo stagingInfo{};
        stagingInfo.type = SDL_GPU_TEXTURETYPE_2D;
        stagingInfo.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        stagingInfo.width = width;
        stagingInfo.height = height;
        stagingInfo.layer_count_or_depth = 1u;
        stagingInfo.num_levels = 1u;
        stagingInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;
        stagingInfo.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        staging = SDL_CreateGPUTexture(device, &stagingInfo);
        if (!staging) {
            error = std::string("SDL_CreateGPUTexture(resolve staging): ") + SDL_GetError();
            return false;
        }
        native = staging;
        sourceX = 0u;
        sourceY = 0u;
    }

    SDL_GPUTransferBuffer *download = ensureDownloadBuffer(bytes, error);
    if (!download) {
        if (staging)
            SDL_ReleaseGPUTexture(device, staging);
        return false;
    }

    auto release = [&]() {
        if (staging)
            SDL_ReleaseGPUTexture(device, staging);
    };

    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(resolve): ") + SDL_GetError();
        release();
        return false;
    }

    if (staging) {
        SDL_GPUBlitInfo blit{};
        blit.source.texture = surface.texture;
        blit.source.x = region.x0 * surface.scale;
        blit.source.y = region.y0 * surface.scale;
        blit.source.w = width * surface.scale;
        blit.source.h = height * surface.scale;
        blit.destination.texture = staging;
        blit.destination.w = width;
        blit.destination.h = height;
        blit.load_op = SDL_GPU_LOADOP_DONT_CARE;
        blit.filter = SDL_GPU_FILTER_NEAREST;
        SDL_BlitGPUTexture(commands, &blit);
    }

    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        error = std::string("SDL_BeginGPUCopyPass(resolve): ") + SDL_GetError();
        SDL_CancelGPUCommandBuffer(commands);
        release();
        return false;
    }
    SDL_GPUTextureRegion source{};
    source.texture = native;
    source.x = sourceX;
    source.y = sourceY;
    source.w = width;
    source.h = height;
    source.d = 1u;
    SDL_GPUTextureTransferInfo destination{};
    destination.transfer_buffer = download;
    destination.pixels_per_row = width;
    destination.rows_per_layer = height;
    SDL_DownloadFromGPUTexture(copy, &source, &destination);
    SDL_EndGPUCopyPass(copy);

    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    if (!fence) {
        error = std::string("SDL_SubmitGPUCommandBufferAndAcquireFence(resolve): ") + SDL_GetError();
        release();
        return false;
    }
    SDL_GPUFence *fences[] = {fence};
    const bool waited = SDL_WaitForGPUFences(device, true, fences, 1u);
    SDL_ReleaseGPUFence(device, fence);
    if (!waited) {
        error = std::string("SDL_WaitForGPUFences(resolve): ") + SDL_GetError();
        release();
        return false;
    }

    void *mapped = SDL_MapGPUTransferBuffer(device, download, false);
    if (!mapped) {
        error = std::string("SDL_MapGPUTransferBuffer(resolve): ") + SDL_GetError();
        release();
        return false;
    }
    std::memcpy(out.data(), mapped, bytes);
    SDL_UnmapGPUTransferBuffer(device, download);
    release();
    return true;
}

// Writes one region of GS-resolution pixels into a surface, point-expanding it
// when the surface is scaled.
bool GsTargetCache::applyCpuPatches(GsSurface &surface, std::string &error,
                                    SDL_GPUCommandBuffer *commands, bool allowQueue) {
    if (surface.cpuPatches.empty()) return true;
    const auto profStart = std::chrono::steady_clock::now();
    struct ProfEnd {
        GsTargetCacheStats &stats;
        std::chrono::steady_clock::time_point start;
        ~ProfEnd() {
            stats.cpuPatchNanos += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start).count());
        }
    } profEnd{m_stats, profStart};
    uint64_t pixels = 0u;
    for (const auto &r : surface.cpuPatches)
        pixels += static_cast<uint64_t>(r.width()) * r.height();
    // Patches are in GS pixels; an upscaled surface takes each as a
    // scale x scale block, like an upload of the whole surface would.
    const uint32_t scale = std::max(surface.scale, 1u);
    const auto patchBytes = [scale](const GsRegion &region) {
        return (region.width() * scale * region.height() * scale * 4u + 255u) & ~255u;
    };
    uint32_t bytes = 0u;
    for (const auto &region : surface.cpuPatches)
        bytes += patchBytes(region);
    std::vector<uint32_t> row, wide;
    const auto fillRows = [&](uint8_t *dest) {
        uint32_t off = 0u;
        for (const auto &region : surface.cpuPatches) {
            const uint32_t width = region.width();
            for (uint32_t y = region.y0; y < region.y1; ++y) {
                uint8_t *out = dest + off +
                               size_t(y - region.y0) * scale * width * scale * 4u;
                if (scale == 1u) {
                    gsReadRowCT32(m_vram.data(), surface.base, surface.bufferWidth,
                                  region.x0, y, width, out);
                    continue;
                }
                row.resize(width);
                gsReadRowCT32(m_vram.data(), surface.base, surface.bufferWidth,
                              region.x0, y, width, reinterpret_cast<uint8_t *>(row.data()));
                // Expanded aside so the wide row is written once per output row.
                wide.resize(size_t(width) * scale);
                for (uint32_t x = 0u; x < width; ++x)
                    for (uint32_t sx = 0u; sx < scale; ++sx)
                        wide[size_t(x) * scale + sx] = row[x];
                for (uint32_t sy = 0u; sy < scale; ++sy)
                    std::memcpy(out + size_t(sy) * width * scale * 4u, wide.data(),
                                size_t(width) * scale * 4u);
            }
            off += patchBytes(region);
        }
    };
    ++m_stats.cpuPatchCalls;
    m_stats.cpuPatchPixels += pixels;
    auto finishBookkeeping = [&]() {
        traceSurface("cpu-patch", surface, pixels);
        for (const auto &region : surface.cpuPatches) {
            GsPageSet pages;
            gsMarkPages(pages, surface.base, surface.bufferWidth, surface.psm, region.width(),
                        region.height(), region.x0, region.y0);
            pages.forEachSet(
                [&](uint32_t page) { surface.pageVersion[page] = ++m_pageGeneration[page]; });
            clearUploadedPages(surface, pages);
            markDateDirtyCells(surface, region);
        }
        surface.cpuPatches.clear();
        ++m_stats.colorRefreshes;
        m_stats.refreshedPixels += pixels;
    };
    SDL_GPUDevice *device = m_device.handle();
    auto fail = [&](const char *operation) {
        error = std::string(operation) + "(target CPU patches): " + SDL_GetError();
        return false;
    };
    if (allowQueue && commands == nullptr) {
        const uint32_t minCapacity = std::max<uint32_t>(bytes, 64u * 1024u * 1024u);
        if (!m_patchArenaMapped) {
            if (!m_patchArena || m_patchArenaCapacity < minCapacity) {
                if (m_patchArena) SDL_ReleaseGPUTransferBuffer(device, m_patchArena);
                SDL_GPUTransferBufferCreateInfo info{};
                info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
                info.size = minCapacity;
                m_patchArena = SDL_CreateGPUTransferBuffer(device, &info);
                m_patchArenaCapacity = m_patchArena ? minCapacity : 0u;
            }
            if (m_patchArena) {
                m_patchArenaMapped = SDL_MapGPUTransferBuffer(device, m_patchArena, true);
                if (m_patchArenaMapped)
                    m_patchArenaUsed = 0u;
            }
        }
        if (m_patchArenaMapped && m_patchArenaUsed + bytes <= m_patchArenaCapacity) {
            const uint32_t start = m_patchArenaUsed;
            fillRows(static_cast<uint8_t *>(m_patchArenaMapped) + start);
            PendingPatchUpload pending;
            pending.surface = &surface;
            pending.texture = surface.texture;
            pending.scale = scale;
            pending.arenaOffset = start;
            pending.regions = surface.cpuPatches;
            m_pendingPatches.push_back(std::move(pending));
            m_patchArenaUsed += bytes;
            finishBookkeeping();
            return true;
        }
    }
    bool recordedInFlush = false;
    uint32_t arenaStart = 0u;
    SDL_GPUTransferBuffer *transfer = nullptr;
    uint8_t *mapped = nullptr;
    if (commands != nullptr) {
        if (!m_patchArenaMapped) {
            const uint32_t wantCapacity = std::max<uint32_t>(bytes, 16u * 1024u * 1024u);
            if (!m_patchArena || m_patchArenaCapacity < wantCapacity) {
                if (m_patchArena) SDL_ReleaseGPUTransferBuffer(device, m_patchArena);
                SDL_GPUTransferBufferCreateInfo info{};
                info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
                info.size = wantCapacity;
                m_patchArena = SDL_CreateGPUTransferBuffer(device, &info);
                m_patchArenaCapacity = m_patchArena ? wantCapacity : 0u;
            }
            if (m_patchArena) {
                m_patchArenaMapped = SDL_MapGPUTransferBuffer(device, m_patchArena, true);
                m_patchArenaUsed = 0u;
            }
        }
        if (m_patchArenaMapped && m_patchArenaUsed + bytes <= m_patchArenaCapacity) {
            recordedInFlush = true;
            arenaStart = m_patchArenaUsed;
            transfer = m_patchArena;
            mapped = static_cast<uint8_t *>(m_patchArenaMapped) + arenaStart;
        }
    }
    if (!recordedInFlush) {
        if (!m_upload || m_uploadCapacity < bytes) {
            if (m_upload) SDL_ReleaseGPUTransferBuffer(device, m_upload);
            SDL_GPUTransferBufferCreateInfo info{};
            info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
            info.size = bytes;
            m_upload = SDL_CreateGPUTransferBuffer(device, &info);
            m_uploadCapacity = m_upload ? bytes : 0u;
        }
        if (!m_upload) return fail("SDL_CreateGPUTransferBuffer");
        // Stage into cached memory first: upload buffers are write-combined,
        // and per-pixel 4-byte stores there cost several times a wide copy.
        m_patchStaging.resize(bytes);
        fillRows(m_patchStaging.data());
        mapped = static_cast<uint8_t *>(SDL_MapGPUTransferBuffer(device, m_upload, true));
        if (!mapped) return fail("SDL_MapGPUTransferBuffer");
        std::memcpy(mapped, m_patchStaging.data(), bytes);
        transfer = m_upload;
    } else {
        fillRows(mapped);
    }
    if (recordedInFlush) {
        m_patchArenaUsed += bytes;
    } else {
        SDL_UnmapGPUTransferBuffer(device, m_upload);
    }
    SDL_GPUCommandBuffer *uploadCommands = commands;
    if (!recordedInFlush) {
        uploadCommands = SDL_AcquireGPUCommandBuffer(device);
        if (!uploadCommands) return fail("SDL_AcquireGPUCommandBuffer");
    }
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(uploadCommands);
    if (!copy) {
        if (!recordedInFlush) SDL_CancelGPUCommandBuffer(uploadCommands);
        return fail("SDL_BeginGPUCopyPass");
    }
    uint32_t sourceOffset = arenaStart;
    for (const auto &region : surface.cpuPatches) {
        SDL_GPUTextureTransferInfo source{};
        source.transfer_buffer = transfer;
        source.offset = sourceOffset;
        source.pixels_per_row = region.width() * scale;
        source.rows_per_layer = region.height() * scale;
        SDL_GPUTextureRegion destination{};
        destination.texture = surface.texture;
        destination.x = region.x0 * scale;
        destination.y = region.y0 * scale;
        destination.w = region.width() * scale;
        destination.h = region.height() * scale;
        destination.d = 1u;
        SDL_UploadToGPUTexture(copy, &source, &destination, false);
        sourceOffset += patchBytes(region);
    }
    SDL_EndGPUCopyPass(copy);
    if (!recordedInFlush) {
        if (!SDL_SubmitGPUCommandBuffer(uploadCommands)) return fail("SDL_SubmitGPUCommandBuffer");
    }
    finishBookkeeping();
    return true;
}

bool GsTargetCache::uploadNative(GsSurface &surface,
                                 const GsRegion &region,
                                 const std::vector<uint8_t> &pixels,
                                 std::string &error) {
    SDL_GPUDevice *device = m_device.handle();
    if (!device || !surface.texture || region.empty())
        return true;
    if (m_gpuSync && !m_gpuSync())
        return false;

    const uint32_t width = region.width();
    const uint32_t height = region.height();
    const size_t bytes = static_cast<size_t>(width) * height * 4u;
    if (pixels.size() < bytes) {
        error = "render target upload has too few pixels";
        return false;
    }

    SDL_GPUTexture *native = nullptr;
    if (surface.scale != 1u) {
        SDL_GPUTextureCreateInfo nativeInfo{};
        nativeInfo.type = SDL_GPU_TEXTURETYPE_2D;
        nativeInfo.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        nativeInfo.width = width;
        nativeInfo.height = height;
        nativeInfo.layer_count_or_depth = 1u;
        nativeInfo.num_levels = 1u;
        nativeInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;
        nativeInfo.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        native = SDL_CreateGPUTexture(device, &nativeInfo);
        if (!native) {
            error = std::string("SDL_CreateGPUTexture(refresh staging): ") + SDL_GetError();
            return false;
        }
    }

    auto release = [&]() {
        if (native)
            SDL_ReleaseGPUTexture(device, native);
    };

    if (!m_upload || m_uploadCapacity < bytes) {
        if (m_upload)
            SDL_ReleaseGPUTransferBuffer(device, m_upload);
        SDL_GPUTransferBufferCreateInfo transferInfo{};
        transferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        transferInfo.size = static_cast<uint32_t>(bytes);
        m_upload = SDL_CreateGPUTransferBuffer(device, &transferInfo);
        m_uploadCapacity = m_upload ? transferInfo.size : 0u;
        if (!m_upload) {
            error = std::string("SDL_CreateGPUTransferBuffer(refresh): ") + SDL_GetError();
            release();
            return false;
        }
    }
    // Submitted copies retain their storage while a later refresh maps a new cycle.
    void *mapped = SDL_MapGPUTransferBuffer(device, m_upload, true);
    if (!mapped) {
        error = std::string("SDL_MapGPUTransferBuffer(refresh): ") + SDL_GetError();
        release();
        return false;
    }
    std::memcpy(mapped, pixels.data(), bytes);
    SDL_UnmapGPUTransferBuffer(device, m_upload);

    SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands) {
        error = std::string("SDL_AcquireGPUCommandBuffer(refresh): ") + SDL_GetError();
        release();
        return false;
    }
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) {
        error = std::string("SDL_BeginGPUCopyPass(refresh): ") + SDL_GetError();
        SDL_CancelGPUCommandBuffer(commands);
        release();
        return false;
    }
    SDL_GPUTextureTransferInfo source{};
    source.transfer_buffer = m_upload;
    source.pixels_per_row = width;
    source.rows_per_layer = height;
    SDL_GPUTextureRegion destination{};
    destination.texture = native ? native : surface.texture;
    destination.x = native ? 0u : region.x0;
    destination.y = native ? 0u : region.y0;
    destination.w = width;
    destination.h = height;
    destination.d = 1u;
    SDL_UploadToGPUTexture(copy, &source, &destination, false);
    SDL_EndGPUCopyPass(copy);

    if (native) {
        SDL_GPUBlitInfo blit{};
        blit.source.texture = native;
        blit.source.w = width;
        blit.source.h = height;
        blit.destination.texture = surface.texture;
        blit.destination.x = region.x0 * surface.scale;
        blit.destination.y = region.y0 * surface.scale;
        blit.destination.w = width * surface.scale;
        blit.destination.h = height * surface.scale;
        // A partial refresh must preserve the other target pixels.
        blit.load_op = SDL_GPU_LOADOP_LOAD;
        blit.filter = SDL_GPU_FILTER_NEAREST;
        SDL_BlitGPUTexture(commands, &blit);
    }

    const bool submitted = SDL_SubmitGPUCommandBuffer(commands);
    release();
    if (!submitted)
        error = std::string("SDL_SubmitGPUCommandBuffer(refresh): ") + SDL_GetError();
    if (submitted) {
        GsPageSet uploaded;
        gsMarkPages(uploaded, surface.base, surface.bufferWidth, surface.psm, region.width(),
                    region.height(), region.x0, region.y0);
        uploaded.forEachSet([&](uint32_t page) { surface.pageVersion[page] = ++m_pageGeneration[page]; });
        markDateDirtyCells(surface, region);
    }
    return submitted;
}

} // namespace tol::gfx
