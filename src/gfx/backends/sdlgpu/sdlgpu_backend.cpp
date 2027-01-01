#include "gfx/backends/sdlgpu/sdlgpu_backend.h"
#include "runtime/tol_env.h"

#include "gfx/backends/sdlgpu/gs_index8_hazard.h"
#include "gfx/backends/sdlgpu/gs_page_watch.h"
#include "gfx/backends/sdlgpu/gs_pixel_mask.h"
#include "gfx/backends/sdlgpu/sdlgpu_device.h"
#include "gfx/backends/sdlgpu/sdlgpu_input.h"
#include "gfx/backends/sdlgpu/sdlgpu_targets.h"
#include "gfx/backends/sdlgpu/sdlgpu_textures.h"
#include "gfx/gs/gs_state.h"
#include "gfx/gs/gs_transfer.h"
#include "gfx/gs/gs_vram.h"
#include "gfx/gsdump/gs_frame_image.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#include <SDL3/SDL.h>
#ifdef _MSC_VER
#include <intrin.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <vector>

// Debug accounting published by ps2xRuntime's GIF frontend (gs_frontend.cpp).
// Declared here rather than in a header so measuring costs no rebuild of the
// recompiled corpus, which includes those headers.
extern "C++" {
extern std::atomic<bool> g_gsFrontendTiming;
extern std::atomic<uint64_t> g_gsFrontendPacketNanos;
extern std::atomic<uint64_t> g_gsFrontendPacketCount;
extern std::atomic<uint64_t> g_gsUploadNativeNanos;
extern std::atomic<uint64_t> g_gsUploadNativeCount;
extern std::atomic<uint64_t> g_tolGsWorkerIdleNanos;
extern std::atomic<uint64_t> g_tolGsWorkerProcNanos;
extern std::atomic<uint64_t> g_tolGsProduceWaitNanos;
extern std::atomic<uint64_t> g_tolGsObserveWaitNanos;
extern std::atomic<uint64_t> g_tolGuestKickTicks;
extern std::atomic<uint64_t> g_tolGsSubmitCallTicks;
}
extern uint64_t gBulkBoundsTicks, gBulkPagesTicks, gBulkAppendTicks, gBulkNoteTicks, gBulkRestTicks;
// The movie and EE counters live in ps2xRuntime's MPEG stub and EE scheduler.
// The GS dump tools, which have neither, define them in guest_stubs.cpp: a
// weak definition here would do for GCC and Clang, but MSVC has none, and a
// second one breaks the game's link there.
extern "C++" {
extern std::atomic<uint64_t> g_mpegGetPictureNanos;
extern std::atomic<uint64_t> g_mpegGetPictureCount;
extern std::atomic<uint64_t> g_mpegWriteFrameNanos;
extern std::atomic<uint64_t> g_mpegWriteFrameCount;
extern std::atomic<uint64_t> g_mpegDemuxNanos;
extern std::atomic<uint64_t> g_mpegDemuxCount;
extern std::atomic<uint64_t> g_mpegDemuxRefusedCount;
extern std::atomic<uint64_t> g_mpegPendingEsPeakBytes;
extern std::atomic<uint64_t> g_eeGuestDispatchCount;
extern std::atomic<uint64_t> g_eeTransferThrowCount;
extern std::atomic<uint64_t> g_eeTransferSuspendCount;
extern std::atomic<uint64_t> g_eeRunLoopIterations;
extern std::atomic<uint64_t> g_eeRunLoopResumeCount;
extern std::atomic<uint64_t> g_eeProcessPendingEventsCount;
extern std::atomic<uint64_t> g_eeEnterGuestCount;
extern std::atomic<uint32_t> g_mpegDemuxThreadId;
extern std::atomic<uint32_t> g_mpegGetPictureThreadId;
}

// ---------------------------------------------------------------------------------------------------------
// Host-side movie frames (TOL_HOST_MOVIE). The runtime decodes MOVIE.AFS with FFmpeg and publishes RGBA
// frames here; the presenter shows the newest one instead of the GS image while a movie is active. This is
// the cleanest place to carry the frame across the runtime/backend boundary without touching the generated
// corpus or the runtime headers. Thread-safe (the decoder runs on the EE host thread, the presenter on the
// producer thread).
namespace tol_host_movie
{
namespace
{
std::mutex gMutex;
std::vector<uint8_t> gPixels;
uint32_t gWidth = 0u;
uint32_t gHeight = 0u;
bool gActive = false;
// Lock-free "a frame is buffered" flag: the guest draw path checks it on every submission, so it must not
// take the frame mutex.
std::atomic<bool> gHasFrame{false};
tol::gfx::SdlGpuBackend *gBackend = nullptr;
} // namespace

void bind(tol::gfx::SdlGpuBackend *backend)
{
    std::lock_guard lock(gMutex);
    gBackend = backend;
}

bool hasFrame()
{
    return gHasFrame.load(std::memory_order_relaxed);
}

void publish(const uint8_t *rgba, uint32_t width, uint32_t height)
{
    if (rgba == nullptr || width == 0u || height == 0u)
        return;
    std::lock_guard lock(gMutex);
    gWidth = width;
    gHeight = height;
    gPixels.assign(rgba, rgba + static_cast<size_t>(width) * height * 4u);
    gActive = true;
    gHasFrame.store(true, std::memory_order_relaxed);
}

void clear()
{
    std::lock_guard lock(gMutex);
    gActive = false;
    gPixels.clear();
    gWidth = gHeight = 0u;
    gHasFrame.store(false, std::memory_order_relaxed);
}

bool copyFrame(uint32_t &width, uint32_t &height, std::vector<uint8_t> &out)
{
    std::lock_guard lock(gMutex);
    if (!gActive || gPixels.empty())
        return false;
    width = gWidth;
    height = gHeight;
    out.assign(gPixels.begin(), gPixels.end());
    return true;
}

// Presents the newest frame on the calling thread (the runtime's presenter thread). Goes straight to the
// backend, so it never takes the guest GS state mutex or waits for the guest's draw queue.
bool present()
{
    tol::gfx::SdlGpuBackend *backend = nullptr;
    {
        std::lock_guard lock(gMutex);
        backend = gBackend;
    }
    return backend != nullptr && hasFrame() && backend->PresentHostMovie();
}
} // namespace tol_host_movie

// TOL_PRESENT_RATE=1: wall time the present thread spends in DisplayPreparedPresentation (swapchain wait,
// draw, present), accumulated for the next [present] line. Single-threaded (the present thread only).
namespace
{
double gProbeDisplayMs = 0.0;
uint32_t gProbeDisplayCount = 0u;
} // namespace

namespace tol::gfx {
namespace {

// TOL_GFX_SCREENSHOT_DIR makes the runtime latch CPU-composed pixels, so the
// paths that would skip or discard that compose have to stand down.
bool gsScreenshotEnabled() {
    static const bool enabled = [] {
        const char *value = tol::env::cstr("TOL_GFX_SCREENSHOT_DIR");
        return value != nullptr && *value != '\0';
    }();
    return enabled;
}

bool tracePresent() {
    static const bool enabled = tol::env::present("TOL_TRACE_GSPRESENT");
    return enabled;
}

bool preferFrameSource() {
    static const bool enabled = tol::env::present("TOL_PREFER_FRAME_SOURCE");
    return enabled;
}

bool nativePresentEnabled() {
    static const bool enabled = !tol::env::present("TOL_GFX_NO_NATIVE_PRESENT");
    return enabled;
}

bool traceSdlGpu() {
    static const bool enabled = tol::env::present("TOL_TRACE_SDLGPU");
    return enabled;
}

bool traceSdlGpuDraw() {
    static const bool enabled = tol::env::present("TOL_TRACE_SDLGPU_DRAW");
    return enabled;
}

// Environment switches read per primitive inside Impl::submit. Looking each one up on every
// call costs a mutex and a map lookup, which is measurable with thousands of primitives per frame.
struct SubmitTraceFlags {
    const char *movieCopy = tol::env::cstr("TOL_TRACE_MOVIECOPY");
    const char *gsPrimEmpty = tol::env::cstr("TOL_TRACE_GSPRIM_EMPTY");
    const char *card = tol::env::cstr("TOL_TRACE_CARD");
    const char *gsOrder = tol::env::cstr("TOL_TRACE_GSORDER");
    const char *dumpVramDraws = tol::env::cstr("TOL_DUMP_VRAM_DRAWS");
    const char *dumpVramPath = tol::env::cstr("TOL_DUMP_VRAM_PATH");
    const char *dumpVramAfter = tol::env::cstr("TOL_DUMP_VRAM_AFTER");
    const char *dumpVramOnTex0 = tol::env::cstr("TOL_DUMP_VRAM_ONTEX0");
    const char *texBind = tol::env::cstr("TOL_TRACE_TEXBIND");
    const char *drawsAfter = tol::env::cstr("TOL_TRACE_DRAWS_AFTER");
    const char *gsDraws = tol::env::cstr("TOL_TRACE_GSDRAWS");
    const char *oseq = tol::env::cstr("TOL_TRACE_OSEQ");
    const char *gsPrimFilter = tol::env::cstr("TOL_TRACE_GSPRIM_FILTER");
    const char *gsPrimWindow = tol::env::cstr("TOL_TRACE_GSPRIM_WINDOW");
    const char *gsPrim = tol::env::cstr("TOL_TRACE_GSPRIM");
    const char *gsFrame = tol::env::cstr("TOL_TRACE_GSFRAME");
    const char *gsTop = tol::env::cstr("TOL_TRACE_GSTOP");
    const char *gsBand = tol::env::cstr("TOL_TRACE_GSBAND");
    const char *skipTex0 = tol::env::cstr("TOL_SKIP_TEX0");
    const char *gsTitle = tol::env::cstr("TOL_TRACE_GSTITLE");
    bool hasAny() const
    {
        return movieCopy || gsPrimEmpty || card || gsOrder || dumpVramDraws || dumpVramPath ||
               dumpVramAfter || dumpVramOnTex0 || texBind || drawsAfter || gsDraws || oseq ||
               gsPrimFilter || gsPrimWindow || gsPrim || gsFrame || gsTop || gsBand || skipTex0 ||
               gsTitle;
    }
};

const SubmitTraceFlags &submitTraceFlags() {
    static const SubmitTraceFlags flags;
    return flags;
}

bool submitTraceActive() {
    static const bool active = submitTraceFlags().hasAny();
    return active;
}

// TOL_GFX_STATS_EVERY=N prints a counter delta every N presented frames; zero
// when unset. The timing behind those numbers is only taken when it is set.
uint32_t statsInterval() {
    static const uint32_t interval = [] {
        const char *value = tol::env::cstr("TOL_GFX_STATS_EVERY");
        const uint32_t every = value != nullptr ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 0u;
        g_gsFrontendTiming.store(every != 0u, std::memory_order_relaxed);
        return every;
    }();
    return interval;
}

// Bound the number of queued GPU submissions. SDL3's Vulkan descriptor-set
// cache lives per in-flight command buffer and only returns to the pool after
// the fence completes; an unbounded backlog allocates a fresh cache (and four
// descriptor pools) for every flush and eventually fails descriptor allocation.
uint32_t gpuSyncInterval() {
    static const uint32_t interval = [] {
        const char *value = tol::env::cstr("TOL_GPU_SYNC_EVERY");
        const long parsed = value != nullptr ? std::atol(value) : 0;
        return static_cast<uint32_t>(parsed > 0 ? parsed : 64);
    }();
    return interval;
}

// SDL3 GPU normalises every backend onto a Y-up clip space, so a GS window
// coordinate (Y down from the top-left) is flipped on the way out of the
// vertex shader. Verified by sdlgpu_raster_tests' orientation case, which
// fails loudly rather than mirroring the image if this is wrong.
constexpr float kClipYDirection = -1.0f;

// GS samples at integer window coordinates; the host samples at n + 0.5.
// Without this shift, bilinear copies mix adjacent texels and corrupt the
// channel-shuffle passes which reinterpret framebuffer pixels as CT16.
constexpr float kSampleOffset = 0.5f;

uint32_t depthMaximumForPsm(uint32_t psm) {
    switch (psm & 0x3fu) {
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        return 0xffffu;
    case GS_PSM_Z24:
        return 0xffffffu;
    case GS_PSM_Z32:
    default:
        return 0xffffffffu;
    }
}

// FBMSK masks individual bits; a host colour write mask is per channel. A
// channel is dropped only when every one of its bits is masked, and a partial
// mask is counted so a scene that depends on one is visible in the stats.
uint8_t colorWriteMaskFromFbmsk(uint32_t fbmsk, bool &partial) {
    uint8_t mask = 0u;
    partial = false;
    const uint32_t channels[4] = {fbmsk & 0xffu, (fbmsk >> 8u) & 0xffu,
                                  (fbmsk >> 16u) & 0xffu, (fbmsk >> 24u) & 0xffu};
    const uint8_t flags[4] = {SDL_GPU_COLORCOMPONENT_R, SDL_GPU_COLORCOMPONENT_G,
                              SDL_GPU_COLORCOMPONENT_B, SDL_GPU_COLORCOMPONENT_A};
    for (int i = 0; i < 4; ++i) {
        if (channels[i] == 0xffu)
            continue;
        if (channels[i] != 0u)
            partial = true;
        mask |= flags[i];
    }
    return mask;
}

struct DrawBatch {
    GsSurface *color = nullptr;
    GsSurface *depth = nullptr;
    GsPipelineKey pipeline{};
    GsVertexUniforms vertexUniforms{};
    GsFragmentUniforms fragmentUniforms{};
    SDL_GPUTexture *texture = nullptr;
    // Palette for an indexed texture sampled directly as R8 indices.
    SDL_GPUTexture *paletteTexture = nullptr;
    // Indexed-from-target sampling: pages[4] is the page mapping uniform.
    bool indexedTarget = false;
    std::array<uint32_t, 4> indexedPages{};
    bool usesBlendConstant = false;
    float blendConstant = 0.0f;
    SDL_Rect scissor{};
    GsRegion written{};
    GsRegion overwritten{};
    GsPageSet writtenPages{};
    uint32_t firstVertex = 0u;
    uint32_t vertexCount = 0u;
    // A live target sampled directly. Its texture is bound when the batch is
    // flushed, after any queued draws into it.
    GsSurface *source = nullptr;
    // VRAM pages the sampled texture reads, for host-write hazard checks.
    GsPageSet texturePages;
    // Exact pages a live target sample reads / a deferred expansion reads,
    // for shared page ownership sync at flush time.
    GsPageSet samplePages;
    GsPageSet expandPages;
    // Samples its own colour target through a snapshot, which the flush takes
    // before this batch when `snapshot` is set and otherwise shares with the
    // batch before it.
    bool feedback = false;
    bool snapshot = false;
    // Destination alpha test reads the colour target, which fixed-function
    // devices cannot sample while rendering to it, so each such draw takes a
    // fresh snapshot bound beside its texture.
    bool dateTest = false;
    // An indexed-from-target draw: at flush time the expansion pass maps the
    // target's CT32 bytes through `deferredPalette` into `texture` right
    // before this draw, so draws keep their primitive order without a submit
    // per draw.
    bool deferredExpand = false;
    // Import this colour view's shared pages before this batch draws. The
    // import runs inside the same command buffer as the queued draws.
    bool prepareColor = false;
    GsSurface *expandSource = nullptr;
    SDL_GPUTexture *deferredPalette = nullptr;
    std::array<uint32_t, 4> deferredPages{};
    uint32_t deferredWidth = 0u;
    uint32_t deferredHeight = 0u;
    GsTextureKey deferredKey{};
    // 4x4 blocks of the source T8 page written by sprites already in this
    // deferred batch. A following sprite whose sampled texels avoid all of
    // them can share the expansion and the draw call (the effect's tile grid
    // is independent in each phase, so ~32 sprites collapse into one pass).
    index8::BlockBits t8Hazard{};
    bool t8HazardValid = false;

    // Everything except the vertex range; two consecutive primitives with the
    // same answer here can share one draw call. One that needs a snapshot of
    // its own starts a new batch. Whether DATE draws may share a batch also
    // depends on their pixel coverage, which Impl::dateMergeSafe checks
    // against the current DATE batch's exact pixel mask.
    bool sameStateAs(const DrawBatch &other) const {
        if (snapshot || other.snapshot || dateTest != other.dateTest)
            return false;
        // Compare the fields that change for nearly every sprite first: the
        // deferred-key/uniform comparisons below are much wider and only matter
        // when the batch really is the same state.
        return color == other.color && depth == other.depth &&
               pipeline == other.pipeline && texture == other.texture &&
               source == other.source && paletteTexture == other.paletteTexture &&
               indexedTarget == other.indexedTarget &&
               (!indexedTarget || indexedPages == other.indexedPages) &&
               deferredExpand == other.deferredExpand && expandSource == other.expandSource &&
               deferredPalette == other.deferredPalette && deferredPages == other.deferredPages &&
               deferredWidth == other.deferredWidth && deferredHeight == other.deferredHeight &&
               deferredKey == other.deferredKey &&
               feedback == other.feedback &&
               usesBlendConstant == other.usesBlendConstant &&
               blendConstant == other.blendConstant &&
               scissor.x == other.scissor.x && scissor.y == other.scissor.y &&
               scissor.w == other.scissor.w && scissor.h == other.scissor.h &&
               std::memcmp(&vertexUniforms, &other.vertexUniforms,
                           sizeof(vertexUniforms)) == 0 &&
               std::memcmp(&fragmentUniforms, &other.fragmentUniforms,
                           sizeof(fragmentUniforms)) == 0;
    }
};

// Adapter from GS primitive/draw state to the pure indexed-page hazard mapper.
index8::Hazard computeT8Hazard(const GSPrimitiveBatch &prim, const DrawBatch &draw) {
    index8::Hazard out;
    const GSDrawState &state = prim.state;
    const GSContext &context = state.context;
    if (!draw.deferredExpand || draw.expandSource == nullptr || draw.color == nullptr)
        return out;
    // A draw whose destination pages do not touch the pages holding the indexed
    // texture cannot change the texture's bytes, whatever its geometry. Such
    // draws can share the batch's one expansion pass freely (overlapping rain
    // particles write the main frame while sampling a separate texture page).
    {
        const GsPageSet &sourcePages =
            draw.expandPages.any() ? draw.expandPages : GsPageSet{};
        if ((draw.writtenPages & sourcePages).none()) {
            out.valid = true;
            return out;
        }
    }
    if (state.prim.type != GS_PRIM_SPRITE || prim.vertexCount != 2u || !state.prim.fst)
        return out;
    GsSurface *target = draw.color;
    GsSurface *source = draw.expandSource;
    if (target->psm != GS_PSM_CT32 || target->scale != 1u || (target->base & 31u) != 0u ||
        source->psm != GS_PSM_CT32 || source->scale != 1u || (source->base & 31u) != 0u)
        return out;
    if (draw.deferredWidth != index8::kPageWidth || draw.deferredHeight != index8::kPageHeight)
        return out;
    const GSVertex &va = prim.vertices[0];
    const GSVertex &vb = prim.vertices[1];
    const GsClampState clamp = gsDecodeClamp(context.clamp);
    const float offsetX = float(context.xyoffset.ofx) / 16.0f;
    const float offsetY = float(context.xyoffset.ofy) / 16.0f;
    index8::SpriteInput in;
    in.u0 = va.u;
    in.v0 = va.v;
    in.u1 = vb.u;
    in.v1 = vb.v;
    in.x0 = va.x - offsetX;
    in.y0 = va.y - offsetY;
    in.x1 = vb.x - offsetX;
    in.y1 = vb.y - offsetY;
    in.linear = state.linearFilter;
    in.scissorX0 = int32_t(context.scissor.x0);
    in.scissorY0 = int32_t(context.scissor.y0);
    in.scissorX1 = int32_t(context.scissor.x1);
    in.scissorY1 = int32_t(context.scissor.y1);
    in.targetBasePage = target->base >> 5u;
    in.targetBufferWidth = target->bufferWidth;
    in.targetWidth = target->width;
    in.targetHeight = target->height;
    in.texturePage = draw.deferredPages[0];
    in.sourceCompatible = true;
    in.rejectSourcePageWrites = draw.expandSource != draw.color;
    in.wrapU = uint32_t(clamp.wrapU);
    in.wrapV = uint32_t(clamp.wrapV);
    in.regionMinU = clamp.minU;
    in.regionMaxU = clamp.maxU;
    in.regionMinV = clamp.minV;
    in.regionMaxV = clamp.maxV;
    return index8::computeSpriteHazard(in);
}

GsRegion primitiveBounds(const GSPrimitiveBatch &batch) {
    const GSContext &context = batch.state.context;
    const GsRegion scissor{context.scissor.x0, context.scissor.y0,
                          context.scissor.x1 + 1u, context.scissor.y1 + 1u};
    const float offsetX = static_cast<float>(context.xyoffset.ofx) / 16.0f;
    const float offsetY = static_cast<float>(context.xyoffset.ofy) / 16.0f;
    float minX = batch.vertices[0].x - offsetX, maxX = minX;
    float minY = batch.vertices[0].y - offsetY, maxY = minY;
    for (uint8_t i = 0u; i < batch.vertexCount; ++i) {
        const float x = batch.vertices[i].x - offsetX;
        const float y = batch.vertices[i].y - offsetY;
        if (!std::isfinite(x) || !std::isfinite(y))
            return scissor;
        minX = std::min(minX, x);
        minY = std::min(minY, y);
        maxX = std::max(maxX, x);
        maxY = std::max(maxY, y);
    }
    // Points and lines are expanded into thin quads around the vertex, so they
    // need a pixel of slack. Sprites and triangles rasterise only pixel centres
    // inside their edges: floor(min)..ceil(max) is already conservative, and
    // the extra pixel used to make a 64x32 tile spill into four VRAM pages,
    // marking neighbouring views dirty on every batch.
    const bool expanded = batch.state.prim.type == GS_PRIM_POINT ||
                          batch.state.prim.type == GS_PRIM_LINE ||
                          batch.state.prim.type == GS_PRIM_LINESTRIP;
    const float pad = expanded ? 1.0f : 0.0f;
    auto clipped = [](float value, uint32_t low, uint32_t high) {
        return static_cast<uint32_t>(std::clamp(value, static_cast<float>(low),
                                               static_cast<float>(high)));
    };
    return {clipped(std::floor(minX) - pad, scissor.x0, scissor.x1),
            clipped(std::floor(minY) - pad, scissor.y0, scissor.y1),
            clipped(std::ceil(maxX) + pad, scissor.x0, scissor.x1),
            clipped(std::ceil(maxY) + pad, scissor.y0, scissor.y1)};
}

GsRegion opaqueSpriteBounds(const GSPrimitiveBatch &batch, const GsSurface &surface,
                            const GsTestState &test) {
    const auto &state = batch.state;
    const auto &context = state.context;
    if (surface.scale != 1u || surface.psm != GS_PSM_CT32 ||
        state.prim.type != GS_PRIM_SPRITE || batch.vertexCount != 2u ||
        state.prim.tme || state.prim.abe ||
        context.frame.fbmsk != 0u || test.destinationAlphaTestEnabled ||
        (test.alphaTestEnabled && test.alphaTest != kAlphaAlways) ||
        (test.depthTestEnabled && test.depthTest != kDepthAlways))
        return {};

    const double x0 = batch.vertices[0].x - context.xyoffset.ofx / 16.0;
    const double y0 = batch.vertices[0].y - context.xyoffset.ofy / 16.0;
    const double x1 = batch.vertices[1].x - context.xyoffset.ofx / 16.0;
    const double y1 = batch.vertices[1].y - context.xyoffset.ofy / 16.0;
    for (double value : {x0, y0, x1, y1})
        if (!std::isfinite(value) || std::floor(value) != value) return {};
    auto clipped = [](double value, uint32_t low, uint32_t high) {
        return static_cast<uint32_t>(std::clamp(value, double(low), double(high)));
    };
    return {clipped(std::min(x0, x1), context.scissor.x0, context.scissor.x1 + 1u),
            clipped(std::min(y0, y1), context.scissor.y0, context.scissor.y1 + 1u),
            clipped(std::max(x0, x1), context.scissor.x0, context.scissor.x1 + 1u),
            clipped(std::max(y0, y1), context.scissor.y0, context.scissor.y1 + 1u)};
}

bool samplesFitSurface(const GSPrimitiveBatch &batch, const GsSurface &surface,
                       GsRegion *coverage = nullptr) {
    const auto &state = batch.state;
    if (!coverage && state.textureWidth <= surface.width && state.textureHeight <= surface.height)
        return true;
    if (!state.prim.fst)
        return false;
    const auto clamp = gsDecodeClamp(state.context.clamp);
    // REPEAT/CLAMP and REGION_CLAMP keep every tap inside the texture or its
    // declared region; REGION_REPEAT bit-mixes addresses and cannot be bounded
    // here.
    if ((clamp.wrapU > kWrapClamp && clamp.wrapU != kWrapRegionClamp) ||
        (clamp.wrapV > kWrapClamp && clamp.wrapV != kWrapRegionClamp))
        return false;
    double minU = batch.vertices[0].u / 16.0, maxU = minU;
    double minV = batch.vertices[0].v / 16.0, maxV = minV;
    for (uint8_t i = 1u; i < batch.vertexCount; ++i) {
        minU = std::min(minU, batch.vertices[i].u / 16.0);
        maxU = std::max(maxU, batch.vertices[i].u / 16.0);
        minV = std::min(minV, batch.vertices[i].v / 16.0);
        maxV = std::max(maxV, batch.vertices[i].v / 16.0);
    }
    // How the fragment shader samples at a scale above 1: a draw on the
    // native grid samples each GS pixel at its own position, as the GS does;
    // any other bilinear draw filters the target's physical texels.
    const double scale = std::max(surface.scale, 1u);
    const uint32_t framePsm = state.context.frame.psm;
    const bool nativeGrid = scale > 1.0 &&
        (!state.linearFilter || framePsm == GS_PSM_CT16 || framePsm == GS_PSM_CT16S);
    const bool physicalTaps = scale > 1.0 && state.linearFilter && !nativeGrid;
    double nativeMinU = minU, nativeMaxU = maxU, nativeMinV = minV, nativeMaxV = maxV;
    if (state.prim.type == GS_PRIM_SPRITE) {
        // Sprite edges are exclusive. Check the samples actually covered,
        // including subpixels at higher scales, rather than the unused far edge.
        // The vertex shader moves geometry half a host pixel, so host pixel h
        // is covered from h = ceil(x * scale) and samples GS position h / scale.
        const auto &a = batch.vertices[0];
        const auto &b = batch.vertices[1];
        auto range = [&](double p0, double p1, double t0, double t1, uint32_t clip0, uint32_t clip1,
                         double &lo, double &hi, double &nativeLo, double &nativeHi) {
            if (p0 == p1 || !std::isfinite(p0) || !std::isfinite(p1)) return false;
            const double first = std::max(std::ceil(std::min(p0, p1) * scale), clip0 * scale);
            const double last = std::min(std::ceil(std::max(p0, p1) * scale) - 1.0,
                                         (clip1 + 1.0) * scale - 1.0);
            if (first > last) {
                // Entirely clipped away: no pixel samples anything, so any
                // in-range tap keeps the coverage inside the surface. A strip
                // copy that hangs past the target edge (u beyond the source
                // target's width) must not fall back to a full texture build.
                lo = hi = nativeLo = nativeHi = 0.0;
                return true;
            }
            auto sample = [&](double pixel) {
                const double position = nativeGrid ? std::floor(pixel / scale) : pixel / scale;
                return t0 + (t1 - t0) * (position - p0) / (p1 - p0);
            };
            lo = std::min(sample(first), sample(last));
            hi = std::max(sample(first), sample(last));
            // Where the GS's own samples end, at each covered GS pixel's
            // position: a bound the upscaled sub-pixels past it may clamp to.
            const auto native = [&](double pixel) {
                return t0 + (t1 - t0) * (std::floor(pixel / scale) - p0) / (p1 - p0);
            };
            nativeLo = std::min(native(first), native(last));
            nativeHi = std::max(native(first), native(last));
            return true;
        };
        const auto &c = state.context;
        if (!range(a.x - c.xyoffset.ofx / 16.0, b.x - c.xyoffset.ofx / 16.0,
                   a.u / 16.0, b.u / 16.0, c.scissor.x0, c.scissor.x1, minU, maxU, nativeMinU, nativeMaxU) ||
            !range(a.y - c.xyoffset.ofy / 16.0, b.y - c.xyoffset.ofy / 16.0,
                   a.v / 16.0, b.v / 16.0, c.scissor.y0, c.scissor.y1, minV, maxV, nativeMinV, nativeMaxV))
            return false;
    }
    auto fits = [&](double lo, double hi, double nativeLo, double nativeHi, uint32_t size,
                    uint32_t extent, GsWrapMode mode, uint32_t regionMin, uint32_t regionMax,
                    uint32_t &first, uint32_t &end) {
        if (physicalTaps) {
            // The two physical texels about position * scale - 0.5, as GS
            // texels. A 1:1 copy lands exactly on a texel, leaving the next
            // one no weight: not a tap.
            lo = std::floor(std::floor(lo * scale - 0.5) / scale);
            hi = std::floor(std::ceil(hi * scale - 0.5 - 1.0 / 256.0) / scale);
            // Sub-pixels past the GS's last sample can reach a texel beyond
            // the target the GS never reads. The shader clamps them to the
            // bound texture, so they only count when the GS's own taps
            // already leave the target.
            if (std::floor(nativeLo - 0.5) >= 0.0)
                lo = std::max(lo, 0.0);
            if (std::ceil(nativeHi - 0.5) < extent)
                hi = std::min(hi, double(extent) - 1.0);
        } else if (state.linearFilter) {
            lo = std::floor(lo - 0.5);
            hi = std::ceil(hi - 0.5);
        } else {
            // The shader's point-sample bias.
            lo = std::floor(lo);
            hi = std::floor(hi + 1.0 / 256.0);
        }
        if (mode == kWrapClamp) {
            lo = std::clamp(lo, 0.0, double(size - 1u));
            hi = std::clamp(hi, 0.0, double(size - 1u));
        } else if (mode == kWrapRegionClamp) {
            const double low = std::min(regionMin, regionMax);
            const double high = std::max(regionMin, regionMax);
            lo = std::clamp(lo, low, high);
            hi = std::clamp(hi, low, high);
        } else {
            if (std::floor(lo / size) != std::floor(hi / size)) {
                lo = 0.0;
                hi = size - 1u;
            } else {
                const double wrap = std::floor(lo / size) * size;
                lo -= wrap;
                hi -= wrap;
            }
        }
        first = uint32_t(lo);
        end = uint32_t(hi) + 1u;
        return lo >= 0.0 && hi < extent;
    };
    GsRegion taps;
    const bool fitsU = fits(minU, maxU, nativeMinU, nativeMaxU, std::max<uint16_t>(state.textureWidth, 1u),
                           surface.width, clamp.wrapU, clamp.minU, clamp.maxU, taps.x0, taps.x1);
    const bool fitsV = fits(minV, maxV, nativeMinV, nativeMaxV, std::max<uint16_t>(state.textureHeight, 1u),
                           surface.height, clamp.wrapV, clamp.minV, clamp.maxV, taps.y0, taps.y1);
    if (coverage) *coverage = taps;
    return fitsU && fitsV;
}

// The pixels a draw can write: exact for a sprite at scale 1, where the vertex
// shader's half-pixel shift covers [ceil(x0), ceil(x1)) as samplesFitSurface
// assumes, and padded like primitiveBounds otherwise.
GsRegion drawnPixels(const GSPrimitiveBatch &batch, const GsSurface &surface) {
    const GSContext &context = batch.state.context;
    if (surface.scale != 1u || batch.state.prim.type != GS_PRIM_SPRITE || batch.vertexCount != 2u)
        return primitiveBounds(batch);
    const double offsetX = context.xyoffset.ofx / 16.0, offsetY = context.xyoffset.ofy / 16.0;
    const double x0 = batch.vertices[0].x - offsetX, x1 = batch.vertices[1].x - offsetX;
    const double y0 = batch.vertices[0].y - offsetY, y1 = batch.vertices[1].y - offsetY;
    for (double value : {x0, x1, y0, y1})
        if (!std::isfinite(value))
            return primitiveBounds(batch);
    auto span = [](double a, double b, uint32_t low, uint32_t high, uint32_t &first, uint32_t &end) {
        first = static_cast<uint32_t>(std::clamp(std::ceil(std::min(a, b)), double(low), double(high)));
        end = static_cast<uint32_t>(std::clamp(std::ceil(std::max(a, b)), double(low), double(high)));
    };
    GsRegion region;
    span(x0, x1, context.scissor.x0, context.scissor.x1 + 1u, region.x0, region.x1);
    span(y0, y1, context.scissor.y0, context.scissor.y1 + 1u, region.y0, region.y1);
    return region;
}

// The texels a draw can sample from a surface, or all of them when its
// coordinates cannot be bounded.
GsRegion sampledTexels(const GSPrimitiveBatch &batch, const GsSurface &surface) {
    GsRegion taps;
    if (samplesFitSurface(batch, surface, &taps) && !taps.empty())
        return taps;
    return surface.wholeRegion();
}

struct FeedbackPadding {
    // The column tail and bottom row are separate: their bounding rectangle
    // would include source pixels still owned by the GPU.
    GsRegion uploads[2];
    bool rightColumn = false;
};

bool canSnapshotFeedback(const GSPrimitiveBatch &batch, const GsSurface &surface,
                          FeedbackPadding &padding) {
    padding = {};
    if (surface.psm != GS_PSM_CT32 && surface.psm != GS_PSM_CT16 &&
        surface.psm != GS_PSM_CT16S) return false;
    if (samplesFitSurface(batch, surface)) return true;
    GsRegion taps;
    samplesFitSurface(batch, surface, &taps);
    if (taps.empty() || taps.x1 > surface.width + 1u ||
        taps.y1 > surface.height + 1u) return false;
    const bool rightColumn = taps.x1 > surface.width;
    const bool bottomRow = taps.y1 > surface.height;
    if (rightColumn) {
        if (surface.psm != GS_PSM_CT32 || surface.width != surface.bufferWidth * 64u ||
            surface.height < 32u || surface.height % 32u != 0u) return false;
        // CT32 pages are 64x32. At the complete GS row pitch, (width,y)
        // aliases (0,y+32): most padding belongs to the live GPU source.
        // Only the last page row lies outside that source and can use VRAM.
        padding.rightColumn = true;
        padding.uploads[0] = {surface.width, surface.height - 32u,
                             surface.width + 1u, surface.height};
    }
    if (bottomRow)
        padding.uploads[1] = {0u, surface.height, surface.width + uint32_t(rightColumn),
                             surface.height + 1u};
    GsPageSet tailPages;
    for (const auto &region : padding.uploads)
        gsMarkPages(tailPages, surface.base, surface.bufferWidth, surface.psm,
                    region.width(), region.height(), region.x0, region.y0);
    // CPU-supplied padding must not alias any live source page, even when
    // the GS address wraps around VRAM or the base is inside a page.
    if ((tailPages & surface.pages).any()) return false;
    return true;
}

// TOL_GFX_TRACE_BATCHES prints one line per draw call: which target, which
// pipeline state, how much geometry. The question it answers is "why is this
// buffer empty" -- either nothing targets it, or something does and is being
// rejected by a test.
bool batchTraceEnabled() {
    static const bool enabled = [] {
        const char *value = tol::env::cstr("TOL_GFX_TRACE_BATCHES");
        return value != nullptr && *value != '\0';
    }();
    return enabled;
}

} // namespace

struct SdlGpuBackend::Impl {
    struct CancelCommands {
        void operator()(SDL_GPUCommandBuffer *commands) const {
            SDL_CancelGPUCommandBuffer(commands);
        }
    };
    using CommandBuffer = std::unique_ptr<SDL_GPUCommandBuffer, CancelCommands>;
    mutable std::mutex mutex;
    SdlGpuDevice device;
    GsVram vram;
    std::unique_ptr<GsTransferEngine> transfer;
    GSTransferCommand transferCommand{};
    bool patchingHostWrite = false;
    // A host write that skipped resolving the pages it covers is still arriving.
    bool coveredTransferOpen = false;

    // Counts the open covered host write if something meets it before its last
    // pixel, once; called before a draw or another transfer.
    void noteTransferInterrupted() {
        if (!coveredTransferOpen)
            return;
        coveredTransferOpen = false;
        const GSTransferSnapshot state = transfer ? transfer->snapshot() : GSTransferSnapshot{};
        if (state.direction == 0u && state.copiedPixels < state.totalPixels)
            ++stats.interruptedCoveredTransfers;
    }
    std::unique_ptr<GsTargetCache> targets;
    std::unique_ptr<GsTextureCache> textures;

    std::vector<GsGpuVertex> vertices;
    std::vector<DrawBatch> batches;
    // The pages the queued batches write, in total and per target: every
    // primitive asks whether queued draws touch what it reads or writes, and
    // scanning hundreds of batches for each one was a tenth of the worker.
    struct PendingTarget {
        const GsSurface *color;
        GsPageSet pages;
    };
    GsPageSet pendingPages{};
    std::vector<PendingTarget> pendingTargets;
    const GsSurface *lastPendingColor = nullptr;
    size_t lastPendingIndex = 0u;
    // The colour view needed no unresolved import as of this epoch. Consecutive
    // primitives draw into one target; skipping the surface walk there keeps
    // 60k-sprite passes from re-walking every render target per sprite.
    GsSurface *preparedColor = nullptr;
    uint64_t preparedColorEpoch = 0u;
    // First batch of this colour must run its deferred alias import at flush.
    GsSurface *streamPrepareSurface = nullptr;
    // Batches carrying a deferred alias import; a host write landing before
    // that import is applied has to flush first so no CPU patch slips in front.
    uint32_t pendingPrepareMarkers = 0u;
    // Palette textures referenced by deferred batches still in the open queue.
    // A palette change only needs a flush when it would rewrite one of these.
    std::vector<SDL_GPUTexture *> openDeferredPalettes;
    uint64_t pendingBlockBits[256] = {};
    bool pendingBlockPrecise = true;
    // Resolved per-primitive work for the last submitted draw state. A run of
    // primitives with the same GS state (one mesh strip or sprite tile) can
    // reuse the colour/depth views, texture binding, pipeline and uniforms
    // instead of re-resolving them for every primitive. Invalidated by any
    // command that can change a cache, target or binding.
    struct SubmitStateCache {
        bool valid = false;
        GSDrawState state{};
        uint64_t epoch = 0u;
        GsSurface *color = nullptr;
        GsSurface *depth = nullptr;
        GsTestState test{};
        DrawBatch draw{};
        DrawBatch alpha{};
        bool alphaPass = false;
        // Whether the full path folded a constant vertex alpha into the blend
        // factor, and the alpha it folded. The blend constant is vertex-derived
        // and not part of GSDrawState, so a later primitive may only reuse this
        // entry if it derives the same factor.
        bool vertexAlphaFixed = false;
        uint8_t vertexAlphaFix = 0u;
        GsPageSet guardPages{};
        float offsetX = 0.0f;
        float offsetY = 0.0f;
        float depthScale = 1.0f;
        // Deferred indexed-from-target draws: the sampled texture pages, cached
        // once per distinct GS state so fast-path triangles only test their own
        // written pages against them.
        GsPageSet deferredSourcePages{};
        // CLUT pages of the cached indexed draw; pending writes there invalidate
        // the palette and force the slow path.
        GsPageSet clutPages{};
    };
    SubmitStateCache submitCache{};
    void invalidateSubmitCache() { submitCache.valid = false; }
    // Last colour view acquired from the target cache. Consecutive primitives
    // usually share FRAME/scissor registers, so the hash lookup and page walk
    // in acquire() are only needed when the request actually changes.
    GsSurface *cachedColorSurface = nullptr;
    uint32_t cachedColorBase = 0u;
    uint32_t cachedColorWidth = 0u;
    uint32_t cachedColorPsm = 0u;
    void invalidateColorCache() { cachedColorSurface = nullptr; }
    GsSurface *acquireColor(const GSContext &context, uint32_t neededWidth,
                            uint32_t neededHeight, std::string &error) {
        const uint32_t base = context.frame.fbp << 5u;
        const uint32_t fbw = context.frame.fbw;
        const uint32_t psm = context.frame.psm;
        if (cachedColorSurface && cachedColorBase == base && cachedColorWidth == fbw &&
            cachedColorPsm == psm && cachedColorSurface->width >= neededWidth &&
            cachedColorSurface->height >= neededHeight)
            return cachedColorSurface;
        GsSurface *surface = targets->acquire(base, fbw, psm, false, neededWidth, neededHeight,
                                              error);
        if (surface) {
            cachedColorSurface = surface;
            cachedColorBase = base;
            cachedColorWidth = fbw;
            cachedColorPsm = psm;
        }
        return surface;
    }
    // Exact pixel coverage of the DATE batch currently at the back of the
    // queue. A following DATE draw can only join it when it writes none of
    // those pixels, because the shared destination-alpha snapshot must stay
    // correct for every draw that reads it.
    GsPixelMask dateMask;
    GsSurface *dateMaskSurface = nullptr;
    bool dateMaskValid = false;
    void resetDateMask(const DrawBatch &batch) {
        dateMaskValid = batch.dateTest && batch.color != nullptr;
        dateMaskSurface = dateMaskValid ? batch.color : nullptr;
        if (!dateMaskValid)
            return;
        dateMask.configure(batch.color->width, batch.color->height);
        dateMask.reset();
        markDateMask(batch);
    }
    void markDateMask(const DrawBatch &batch) {
        if (!dateMaskValid || dateMaskSurface != batch.color)
            return;
        dateMask.mark(batch.written.x0, batch.written.y0, batch.written.x1, batch.written.y1);
    }
    bool dateMergeSafe(const DrawBatch &last, const DrawBatch &candidate) const {
        if (!candidate.dateTest)
            return true;
        // DATE only reads the destination alpha bit. A draw whose pipeline
        // leaves the alpha channel untouched cannot change that bit, so a run
        // of such draws (same state, checked by sameStateAs) may overlap freely
        // and still share the one snapshot taken before the batch.
        if ((candidate.pipeline.colorWriteMask & SDL_GPU_COLORCOMPONENT_A) == 0u)
            return true;
        if (!dateMaskValid || dateMaskSurface != candidate.color || !last.dateTest ||
            last.color != candidate.color)
            return false;
        return !dateMask.intersects(candidate.written.x0, candidate.written.y0,
                                    candidate.written.x1, candidate.written.y1);
    }
    void notePending(const GSDrawState &state, const GsRegion &exactBbox, const GsSurface *color,
                     const GsPageSet &pages, bool wholePages = false) {
        pendingPages |= pages;
        if (wholePages) {
            // A deferred-from-target draw's exact blocks are only consulted by
            // CPU texture acquisition; marking the 32 blocks of each written
            // page at once is conservative and far cheaper per sprite.
            pages.forEachSet([&](uint32_t page) {
                const uint32_t block = page * 32u;
                if (block < 16384u) {
                    const uint32_t word = block >> 6u;
                    const uint32_t shift = block & 63u;
                    pendingBlockBits[word] |=
                        uint64_t{0xffffffffu} << shift;
                }
            });
        } else if (color != nullptr && color->psm == GS_PSM_CT32 && color->scale == 1u &&
                   !exactBbox.empty()) {
            const uint32_t bx0 = exactBbox.x0 >> 3u;
            const uint32_t bx1 = (exactBbox.x1 - 1u) >> 3u;
            const uint32_t by0 = exactBbox.y0 >> 3u;
            const uint32_t by1 = (exactBbox.y1 - 1u) >> 3u;
            const bool alignedBase = (color->base & 31u) == 0u;
            const uint32_t basePage = alignedBase ? ((color->base >> 5u) % kGsPageCount) : 0u;
            const uint32_t pagesPerRow = alignedBase ? color->bufferWidth : 0u;
            for (uint32_t by = by0; by <= by1; ++by) {
                for (uint32_t bx = bx0; bx <= bx1; ++bx) {
                    const uint32_t block =
                        alignedBase
                            ? (((basePage + (by >> 2u) * pagesPerRow + (bx >> 3u)) << 5u) +
                               GSPSMCT32::blockTable32[by & 3u][bx & 7u])
                            : (GSPSMCT32::addrPSMCT32(color->base, color->bufferWidth,
                                                      bx * 8u, by * 8u) >> 8u);
                    if (block < 16384u)
                        pendingBlockBits[block >> 6u] |= uint64_t{1} << (block & 63u);
                }
            }
        } else {
            pendingBlockPrecise = false;
        }
        if (lastPendingColor == color && lastPendingIndex < pendingTargets.size() &&
            pendingTargets[lastPendingIndex].color == color) {
            pendingTargets[lastPendingIndex].pages |= pages;
            return;
        }
        for (size_t idx = pendingTargets.size(); idx-- > 0u;) {
            if (pendingTargets[idx].color == color) {
                pendingTargets[idx].pages |= pages;
                lastPendingColor = color;
                lastPendingIndex = idx;
                return;
            }
        }
        pendingTargets.push_back({color, pages});
        lastPendingColor = color;
        lastPendingIndex = pendingTargets.size() - 1u;
    }
    void clearBatches() {
        invalidateSubmitCache();
        batches.clear();
        preparedColor = nullptr;
        streamPrepareSurface = nullptr;
        pendingPrepareMarkers = 0u;
        openDeferredPalettes.clear();
        pendingPages.reset();
        pendingTargets.clear();
        lastPendingColor = nullptr;
        lastPendingIndex = 0u;
        std::memset(pendingBlockBits, 0, sizeof(pendingBlockBits));
        pendingBlockPrecise = true;
        dateMaskValid = false;
        dateMaskSurface = nullptr;
    }
    bool pendingDrawsTouchTexture(const GSDrawState &state) const {
        if (!textures || pendingPages.none())
            return false;
        return textures->sourceTouchesPending(state, pendingPages, pendingBlockBits, pendingBlockPrecise);
    }

    SDL_GPUBuffer *vertexBuffer = nullptr;
    uint32_t vertexBufferCapacity = 0u;
    SDL_GPUTransferBuffer *vertexUpload = nullptr;
    uint32_t vertexUploadCapacity = 0u;
    SDL_GPUTexture *dummyTexture = nullptr;
    // Snapshot textures, one per size. Copies into them cycle, so each draw
    // keeps the snapshot it sampled while later ones are taken.
    struct FeedbackTexture {
        uint32_t width, height;
        SDL_GPUTexture *texture;
    };
    std::vector<FeedbackTexture> feedbackTextures;
    // What the feedback batches at the end of the queue have drawn since their
    // snapshot. A draw that reads none of it can share that snapshot.
    GsRegion feedbackWritten;

    // Set when this backend owns the window. Present() then composes into the
    // swapchain instead of handing pixels back through host memory.
    SDL_Window *window = nullptr;
    // Staging for the fallback path, where the frame had to be composed on the
    // CPU and has to get back onto the GPU to be shown.
    SDL_GPUTexture *presentUpload = nullptr;
    uint32_t presentUploadWidth = 0u;
    uint32_t presentUploadHeight = 0u;
    struct PresentationSlot {
        SDL_GPUTexture *texture = nullptr;
        uint32_t width = 0u, height = 0u;
        SDL_GPUFence *prepared = nullptr, *displayed = nullptr;
        bool leased = false;
    };
    struct PresentationPool {
        std::mutex mutex;
        std::condition_variable available;
        std::array<PresentationSlot, 3> slots{};
        bool closing = false;
    };
    struct PreparedFrame final : GSPreparedPresentation {
        std::shared_ptr<PresentationPool> pool;
        size_t slot;
        PresentationFrame frame;
        bool haveFrame = false, gsActive = false, download = false;
        PreparedFrame(std::shared_ptr<PresentationPool> pool, size_t slot)
            : pool(std::move(pool)), slot(slot) {}
        ~PreparedFrame() override {
            std::lock_guard lock(pool->mutex);
            pool->slots[slot].leased = false;
            pool->available.notify_one();
        }
    };
    std::shared_ptr<PresentationPool> presentationPool = std::make_shared<PresentationPool>();
    PresentationSlot *preparingSlot = nullptr;
    // Worker-only aliases into the slot currently being prepared.
    SDL_GPUTexture *presentSource = nullptr;
    uint32_t presentSourceWidth = 0u;
    uint32_t presentSourceHeight = 0u;
    bool windowCloseRequested = false;
    SdlPadInput pad;

    // Window-thread state: the overlay, how the picture is fitted, and the
    // textures the fitting and captures need.
    SdlGpuOverlay *overlay = nullptr;
    bool overlayCaptured = false;
    SdlGpuDisplayOptions displayOptions{};
    SDL_GPUPresentMode appliedPresentMode = SDL_GPU_PRESENTMODE_VSYNC;
    SdlGpuBackend::GameWidescreenQuery widescreenQuery = nullptr;
    size_t lastDisplayedSlot = SIZE_MAX;
    // Anything shown, and the last frame the game itself presented.
    std::chrono::steady_clock::time_point lastShown{};
    std::chrono::steady_clock::time_point lastGameFrame{};
    SdlGpuRect lastRect{};
    struct ScratchTexture {
        SDL_GPUTexture *texture = nullptr;
        uint32_t width = 0u, height = 0u;
        SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_INVALID;
    };
    ScratchTexture sharpTexture, compositeTexture, captureTexture;
    struct CaptureRequest {
        bool withOverlay = false;
        SdlGpuCaptureCallback done;
    };
    std::vector<CaptureRequest> captureRequests;
    std::string lastWindowError;
    std::atomic<uint32_t> requestedScale{0u};
    std::atomic<uint32_t> activeScale{1u};
    // Removes the PS2's one-line display blend; read by the composing thread.
    // TOL_GFX_REMOVE_LINE_BLEND sets it for the trace replay, which has no menu.
    std::atomic<bool> removeLineBlend{tol::env::present("TOL_GFX_REMOVE_LINE_BLEND")};
    uint64_t previousPresentDraws = 0u;
    uint64_t previousPresentTransfers = 0u;
    uint64_t titlePresents = 0u;
    uint64_t titleActiveFrames = 0u;
    uint64_t titleCompletedStart = 0u;
    bool nativeCaptureAttempted = false;
    uint32_t nativeCaptureNumber = 0u;
    SdlGpuBackend::CompletedRenderCounter completedRenderCounter = nullptr;
    std::chrono::steady_clock::time_point titleSampleStart{};

    bool inSubmit = false;
    int profStage = 0;
    uint32_t profFlushCounts[64] = {};
    struct StageGuard {
        int &stage;
        int previous;
        StageGuard(int &s, int next) : stage(s), previous(s) { stage = next; }
        ~StageGuard() { stage = previous; }
    };
    uint32_t scale = 1u;
    SdlGpuStats stats{};
    enum ProfIdx {
        kProfSubmit = 0, kProfAcquire, kProfPrepare, kProfFast, kProfTex, kProfTail,
        kProfFlush, kProfRefresh, kProfChunkSetup, kProfLoopPrep, kProfLoopExpand,
        kProfLoopDate, kProfPassBegin, kProfPipeline, kProfSampler, kProfDraw,
        kProfSubmitCmd, kProfWaitIdle, kProfChunkCopies, kProfChunkUploads, kProfChunkVerts,
        kProfLoopPrepCopies, kProfTexPre, kProfTexDefer, kProfTexAcquire, kProfFlushIn,
        kProfFlushOut, kProfLoopTotal, kProfFlushPrep, kProfFlushTex, kProfFlushTexPre,
        kProfFlushTexPal, kProfFlushSnap, kProfBeginTransfer, kProfEndTransfer,
        kProfUploadImage, kProfPreparePresent, kProfDisplayPresent, kProfBulkRun,
        kProfSyncRecord, kProfFlushCall, kProfSyncCall, kProfCount
    };
    uint64_t profNanos[kProfCount] = {};
    struct ProfTimer {
        ProfTimer(Impl &, uint64_t *, int) {}
    };
    static bool profEnabled() {
        static const bool on = tol::env::present("TOL_PROF2");
        return on;
    }
    struct ClassStat {
        uint32_t fbp, fbw, fpsm, cw, ch, tme, tbp0, tpsm, type, abe, tw, th;
        uint64_t count = 0u;
    };
    std::vector<ClassStat> classStats;
    std::vector<ClassStat> batchStats;
    std::vector<ClassStat> fastStats;
    std::vector<std::pair<uint32_t, uint64_t>> passByBase;
    uint64_t passTargetBreaks = 0u, passPrepareBreaks = 0u, passExpandBreaks = 0u,
             passSnapshotBreaks = 0u, passDateBreaks = 0u;
    uint64_t prepareColorCalls = 0u, deferredExpandCalls = 0u, snapshotCalls = 0u,
             dateCopyCalls = 0u;
    uint32_t orderLastFrame = ~0u;
    uint64_t dbgPrim508 = 0u, dbgPush508 = 0u, dbgMergeFast508 = 0u, dbgMergeSlow508 = 0u;
    uint64_t profFastHits = 0u, profSlowCalls = 0u;
    uint32_t orderPrevPrims = 0u;
    uint32_t orderPrims = 0u;
    uint32_t orderLogged = 0u;
    bool orderActive = false;
    bool orderDone = false;
    uint64_t dbgFail[16] = {};
    uint64_t dbgFastMerge = 0u, dbgSlowMerge = 0u, dbgPush = 0u;
    uint64_t dbgDirectTarget = 0u, dbgDeferredExpand = 0u, dbgLiveSample = 0u,
             dbgFeedback = 0u, dbgTexAcquire = 0u, dbgIndexedOther = 0u;
    struct DbgClass { uint32_t fbp, tme, tbp0, psm, type, abe, tw, th; uint64_t count; };
    std::vector<DbgClass> dbgClasses;
    struct DbgFail6 { uint32_t fbp, tbp0, cbp, psm, cpsm, dm, tw, th, o0, oc, pc, gc; uint64_t count; };
    std::vector<DbgFail6> dbgFail6;
    struct DbgFail8 { uint32_t fbp, tbp0, tme, type, abe, iip, tw, th, fw, fh, texw, texh, scatter; uint64_t count; };
    std::vector<DbgFail8> dbgFail8;
    uint32_t submittedChunksSinceGpuIdle = 0u;
    std::string lastError;

    // Wall time spent inside backend entry points, so a slow frame can be
    // attributed to the renderer or to everything else -- guest code, the GIF
    // frontend, the movie decoder -- without a profiler.
    uint64_t backendNanos = 0u;
    std::atomic<uint64_t> displayNanos{0u};

    // Only the stats report reads the total, and two clock reads per command
    // cost the worker a couple of percent.
    struct ScopedTimer {
        uint64_t &sink;
        bool timed = statsInterval() != 0u;
        std::chrono::steady_clock::time_point start =
            timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        explicit ScopedTimer(uint64_t &target) : sink(target) {}
        ~ScopedTimer() {
            if (!timed)
                return;
            sink += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count());
        }
    };
    struct DisplayTimer {
        std::atomic<uint64_t> &sink;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        explicit DisplayTimer(std::atomic<uint64_t> &sink) : sink(sink) {}
        ~DisplayTimer() {
            sink.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
        }
    };

    bool setError(std::string message) {
        lastError = std::move(message);
        return false;
    }

    // -----------------------------------------------------------------
    // Local-memory synchronisation
    // -----------------------------------------------------------------

    // Draws are deferred, so anything that touches local memory has to land
    // them first: otherwise a transfer would overwrite a region whose pending
    // draws had not happened yet, and the draws would then be applied on top.
    bool settleFor(const GsPageSet &pages, bool hostWrite = false, const GsPageSet &covered = {}) {
        if (!flushDraws())
            return false;
        std::string error;
        if (!(hostWrite ? targets->resolveForHostWrite(pages, error, covered) : targets->resolve(pages, error)))
            return setError(std::move(error));
        return true;
    }

    bool settleAll() {
        if (!flushDraws())
            return false;
        std::string error;
        if (!targets->resolveAll(error))
            return setError(std::move(error));
        return true;
    }

    // A host write only has to land queued draws first when one of them
    // writes, samples or aliases the pages the write touches. Tiny UI/palette
    // uploads interleaved with unrelated draws were submitting every batch.
    bool pendingDrawsTouchPages(const GsPageSet &pages) const {
        if (pages.none())
            return false;
        if (pendingPrepareMarkers != 0u)
            return true;
        if ((pendingPages & pages).any())
            return true;
        if (targets && targets->pendingCopiesTouch(pages))
            return true;
        for (const DrawBatch &batch : batches) {
            if (batch.source && (batch.source->pages & pages).any())
                return true;
            if ((batch.texturePages & pages).any())
                return true;
        }
        return false;
    }

    bool resolveHostWriteNow(const GsPageSet &pages, const GsPageSet &covered) {
        std::string error;
        if (!targets->resolveForHostWrite(pages, error, covered))
            return setError(std::move(error));
        return true;
    }

    bool settleForHostWrite(const GsPageSet &pages, const GsPageSet &covered) {
        if (pendingDrawsTouchPages(pages) && !flushDraws())
            return false;
        return resolveHostWriteNow(pages, covered);
    }

    // True when a queued batch draws into any of these pages, so their content
    // is not yet in the render target -- let alone in local memory.
    bool pendingDrawsTouch(const GsPageSet &pages) const {
        return (pendingPages & pages).any();
    }

    bool pendingDrawsTouchOthers(const GsPageSet &pages, const GsSurface *surface) const {
        for (const auto &target : pendingTargets) {
            if (target.color != surface && (target.pages & pages).any())
                return true;
        }
        return false;
    }

    // A local-to-local transfer between CT32 render targets, done on the GPU.
    // The CPU path reads both targets back -- a stall each, and at a scale
    // above 1 a downsample -- and TOL copies 8-bit texture strips inside its
    // character layer for every frame of a dialogue close-up. The swizzle
    // tables say which source byte lands in which destination byte; the GPU
    // applies that per sub-sample plane. Anything else keeps the CPU path.
    bool gpuLocalCopy(const GSTransferCommand &command) {
        static const bool disabled = tol::env::present("TOL_GFX_CPU_LOCAL_COPY");
        const GSBitBltBuf &blt = command.bitbltbuf;
        const uint32_t psm = blt.spsm & 0x3fu;
        if (disabled || command.direction != 2u || psm != (blt.dpsm & 0x3fu))
            return false;
        uint32_t bytesPerPixel = 0u;
        switch (psm) {
        case GS_PSM_T8: bytesPerPixel = 1u; break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S: bytesPerPixel = 2u; break;
        case GS_PSM_CT24: bytesPerPixel = 3u; break;
        case GS_PSM_CT32: bytesPerPixel = 4u; break;
        default: return false;
        }
        const uint32_t width = command.trxreg.rrw, height = command.trxreg.rrh;
        if (width == 0u || height == 0u || width * height > 512u * 512u)
            return false;
        const uint32_t sbw = std::max<uint32_t>(blt.sbw, 1u), dbw = std::max<uint32_t>(blt.dbw, 1u);
        GsPageSet sourcePages, destinationPages;
        gsMarkPages(sourcePages, blt.sbp, sbw, psm, width, height, command.trxpos.ssax, command.trxpos.ssay);
        gsMarkPages(destinationPages, blt.dbp, dbw, psm, width, height, command.trxpos.dsax, command.trxpos.dsay);
        GsSurface *from = targets->nativeOwner(sourcePages, true);
        GsSurface *to = targets->nativeOwner(destinationPages, true);
        if (!from || !to || from->scale != to->scale || !from->texture || !to->texture)
            return false;

        constexpr uint32_t kGsVramBytes = 4u * 1024u * 1024u;
        auto address = [psm](uint32_t base, uint32_t bw, uint32_t x, uint32_t y) {
            switch (psm) {
            case GS_PSM_T8: return GSPSMT8::addrPSMT8(base, bw, x, y);
            case GS_PSM_CT16: return GSPSMCT16::addrPSMCT16(base, bw, x, y);
            case GS_PSM_CT16S: return GSPSMCT16::addrPSMCT16S(base, bw, x, y);
            default: return GSPSMCT32::addrPSMCT32(base, bw, x, y);
            }
        };
        // Where each word of a page sits in a CT32 page: the inverse swizzle.
        static const std::array<uint16_t, 2048> wordPixel = [] {
            std::array<uint16_t, 2048> table{};
            for (uint32_t y = 0u; y < 32u; ++y)
                for (uint32_t x = 0u; x < 64u; ++x)
                    table[GSPSMCT32::addrPSMCT32(0u, 1u, x, y) >> 2u] = static_cast<uint16_t>(x | (y << 8u));
            return table;
        }();
        // A byte address as (pixel, byte) of a CT32 surface covering whole pages.
        auto place = [](const GsSurface &surface, uint32_t byteAddress, uint32_t &x, uint32_t &y) {
            const uint32_t page = (byteAddress >> 13u) % kGsPageCount;
            const uint32_t relative = (page + kGsPageCount - (surface.base >> 5u)) % kGsPageCount;
            const uint16_t pixel = wordPixel[(byteAddress & 8191u) >> 2u];
            x = (relative % surface.bufferWidth) * 64u + (pixel & 0xffu);
            y = (relative / surface.bufferWidth) * 32u + (pixel >> 8u);
            return x < surface.width && y < surface.height;
        };

        struct Byte {
            uint32_t x, y, byte, code;
        };
        std::vector<Byte> bytes;
        std::vector<uint32_t> sourceAddresses, destinationAddresses;
        bytes.reserve(size_t(width) * height * bytesPerPixel);
        GsRegion box{~0u, ~0u, 0u, 0u};
        for (uint32_t row = 0u; row < height; ++row) {
            for (uint32_t column = 0u; column < width; ++column) {
                const uint32_t source = address(blt.sbp, sbw, command.trxpos.ssax + column, command.trxpos.ssay + row);
                const uint32_t destination = address(blt.dbp, dbw, command.trxpos.dsax + column, command.trxpos.dsay + row);
                for (uint32_t i = 0u; i < bytesPerPixel; ++i) {
                    const uint32_t sourceByte = (source + i) & (kGsVramBytes - 1u);
                    const uint32_t destinationByte = (destination + i) & (kGsVramBytes - 1u);
                    uint32_t sx, sy, dx, dy;
                    if (!place(*from, sourceByte, sx, sy) || !place(*to, destinationByte, dx, dy))
                        return false;
                    bytes.push_back({dx, dy, destinationByte & 3u,
                                     0x80000000u | ((sourceByte & 3u) << 24u) | (sy << 12u) | sx});
                    sourceAddresses.push_back(sourceByte);
                    destinationAddresses.push_back(destinationByte);
                    box.x0 = std::min(box.x0, dx);
                    box.y0 = std::min(box.y0, dy);
                    box.x1 = std::max(box.x1, dx + 1u);
                    box.y1 = std::max(box.y1, dy + 1u);
                }
            }
        }
        // Overlapping ranges depend on the GS's scan order; the CPU follows it.
        std::sort(sourceAddresses.begin(), sourceAddresses.end());
        for (uint32_t destination : destinationAddresses)
            if (std::binary_search(sourceAddresses.begin(), sourceAddresses.end(), destination))
                return false;

        std::string error;
        const bool lazyFrom = targets->lazyPageSyncCapable(*from);
        const bool lazyTo = targets->lazyPageSyncCapable(*to);
        if (lazyFrom || lazyTo) {
            SDL_GPUCommandBuffer *cmds = SDL_AcquireGPUCommandBuffer(device.handle());
            if (!cmds)
                return setError(std::string("SDL_AcquireGPUCommandBuffer(local copy sync): ") +
                                SDL_GetError());
            targets->beginPatchRecording(cmds);
            bool ok = true;
            if (lazyFrom && targets->needsPageSync(*from, sourcePages))
                ok = targets->syncSurfacePages(*from, sourcePages, error, cmds, false);
            if (ok && to != from && lazyTo &&
                targets->needsPageSync(*to, destinationPages))
                ok = targets->syncSurfacePages(*to, destinationPages, error, cmds, false);
            if (ok)
                ok = targets->recordPendingPatches(cmds, error);
            if (ok && targets->hasPendingCopies())
                ok = targets->recordPendingCopies(cmds, error);
            targets->endPatchRecording();
            if (!ok) {
                SDL_CancelGPUCommandBuffer(cmds);
                return setError(std::move(error));
            }
            if (!SDL_SubmitGPUCommandBuffer(cmds))
                return setError(std::string("SDL_SubmitGPUCommandBuffer(local copy sync): ") +
                                SDL_GetError());
        } else {
            if (!targets->refresh(*from, error) ||
                (to != from && !targets->refresh(*to, error)))
                return setError(std::move(error));
        }
        std::vector<uint32_t> mapping(size_t(box.width()) * box.height() * 4u, 0u);
        for (const Byte &byte : bytes)
            mapping[(size_t(byte.y - box.y0) * box.width() + (byte.x - box.x0)) * 4u + byte.byte] = byte.code;
        const SDL_Rect rect{int(box.x0), int(box.y0), int(box.width()), int(box.height())};
        {
            if (!device.localCopy(from->texture, to->texture, to->width, to->height, to->scale, rect, mapping, error))
                return setError(std::move(error));
        }
        targets->markDrawn(*to, box);
        // Other views of those pages are stale now; the destination keeps them.
        targets->invalidate(destinationPages, true);
        if (textures)
            textures->invalidate(destinationPages, GsTextureCache::InvalidationSource::Draw);
        ++stats.gpuLocalCopies;
        return true;
    }

    // A write to local memory invalidates both caches: a render target holding
    // that region is now stale, and so is any texture built from it.
    void invalidatePages(const GsPageSet &pages) {
        if (!patchingHostWrite)
            targets->invalidate(pages);
        if (textures)
            textures->invalidate(pages, GsTextureCache::InvalidationSource::HostWrite);
    }

    // -----------------------------------------------------------------
    // Primitive assembly
    // -----------------------------------------------------------------

    static GsGpuVertex makeVertex(const GSVertex &vertex,
                                  const GSDrawState &state,
                                  float offsetX,
                                  float offsetY,
                                  float depthScale) {
        GsGpuVertex out{};
        out.x = vertex.x - offsetX;
        out.y = vertex.y - offsetY;
        out.z = std::clamp(static_cast<float>(vertex.z * depthScale), 0.0f, 1.0f);
        out.q = vertex.q;
        if (state.prim.fst) {
            // UV is a 1/16-texel fixed-point pair.
            out.s = static_cast<float>(vertex.u) / 16.0f;
            out.t = static_cast<float>(vertex.v) / 16.0f;
        } else {
            out.s = vertex.s;
            out.t = vertex.t;
        }
        out.r = static_cast<float>(vertex.r) / 255.0f;
        out.g = static_cast<float>(vertex.g) / 255.0f;
        out.b = static_cast<float>(vertex.b) / 255.0f;
        out.a = static_cast<float>(vertex.a) / 255.0f;
        out.fog = static_cast<float>(vertex.fog) / 255.0f;
        return out;
    }

    // Expands one GS primitive into triangles. Points and lines become thin
    // quads rather than host points and lines, whose rasterisation rules and
    // width limits vary by driver.
    void appendPrimitive(const GSPrimitiveBatch &batch,
                         float offsetX,
                         float offsetY,
                         float depthScale) {
        const GSDrawState &state = batch.state;
        auto convert = [&](const GSVertex &vertex) {
            return makeVertex(vertex, state, offsetX, offsetY, depthScale);
        };
        auto quad = [&](const GsGpuVertex &a, const GsGpuVertex &b, const GsGpuVertex &c,
                        const GsGpuVertex &d) {
            const size_t base = vertices.size();
            vertices.resize(base + 6u);
            vertices[base] = a;
            vertices[base + 1u] = b;
            vertices[base + 2u] = c;
            vertices[base + 3u] = a;
            vertices[base + 4u] = c;
            vertices[base + 5u] = d;
        };
        // IIP=0 selects one flat colour for the whole primitive: the GS uses
        // the last vertex of a line/triangle, the only vertex of a point and
        // vertex 2 of a sprite (handled below). Copy it to every corner so
        // the host's interpolated varying stays constant like the GS.
        auto applyFlatColor = [&](GsGpuVertex &dst, const GSVertex &source) {
            dst.r = static_cast<float>(source.r) / 255.0f;
            dst.g = static_cast<float>(source.g) / 255.0f;
            dst.b = static_cast<float>(source.b) / 255.0f;
            dst.a = static_cast<float>(source.a) / 255.0f;
        };

        switch (state.prim.type) {
        case GS_PRIM_POINT: {
            const GsGpuVertex v = convert(batch.vertices[0]);
            GsGpuVertex a = v, b = v, c = v, d = v;
            a.x = std::floor(v.x);
            a.y = std::floor(v.y);
            b.x = a.x + 1.0f;
            b.y = a.y;
            c.x = a.x + 1.0f;
            c.y = a.y + 1.0f;
            d.x = a.x;
            d.y = a.y + 1.0f;
            quad(a, b, c, d);
            break;
        }
        case GS_PRIM_LINE:
        case GS_PRIM_LINESTRIP: {
            GsGpuVertex v0 = convert(batch.vertices[0]);
            GsGpuVertex v1 = convert(batch.vertices[1]);
            if (!state.prim.iip) {
                applyFlatColor(v0, batch.vertices[1]);
                applyFlatColor(v1, batch.vertices[1]);
            }
            float dx = v1.x - v0.x;
            float dy = v1.y - v0.y;
            const float length = std::sqrt(dx * dx + dy * dy);
            if (length < 1.0e-6f) {
                GsGpuVertex a = v0, b = v0, c = v0, d = v0;
                b.x += 1.0f;
                c.x += 1.0f;
                c.y += 1.0f;
                d.y += 1.0f;
                quad(a, b, c, d);
                break;
            }
            // Half a pixel either side of the centre line.
            const float nx = -dy / length * 0.5f;
            const float ny = dx / length * 0.5f;
            GsGpuVertex a = v0, b = v0, c = v1, d = v1;
            a.x = v0.x + nx;
            a.y = v0.y + ny;
            b.x = v0.x - nx;
            b.y = v0.y - ny;
            c.x = v1.x - nx;
            c.y = v1.y - ny;
            d.x = v1.x + nx;
            d.y = v1.y + ny;
            quad(a, b, c, d);
            break;
        }
        case GS_PRIM_TRIANGLE:
        case GS_PRIM_TRISTRIP:
        case GS_PRIM_TRIFAN: {
            GsGpuVertex v0 = convert(batch.vertices[0]);
            GsGpuVertex v1 = convert(batch.vertices[1]);
            GsGpuVertex v2 = convert(batch.vertices[2]);
            if (!state.prim.iip) {
                applyFlatColor(v0, batch.vertices[2]);
                applyFlatColor(v1, batch.vertices[2]);
                applyFlatColor(v2, batch.vertices[2]);
            }
            const size_t base = vertices.size();
            vertices.resize(base + 3u);
            vertices[base] = v0;
            vertices[base + 1u] = v1;
            vertices[base + 2u] = v2;
            break;
        }
        case GS_PRIM_SPRITE: {
            const GSVertex &g0 = batch.vertices[0];
            const GSVertex &g1 = batch.vertices[1];
            // A sprite takes its colour, depth and fog from the second vertex;
            // only position and texture coordinates come from both.
            const GsGpuVertex corner = convert(g1);
            const float ax = g0.x - offsetX;
            const float bx = corner.x;
            const float ay = g0.y - offsetY;
            const float by = corner.y;
            const float as = state.prim.fst ? static_cast<float>(g0.u) / 16.0f : g0.s;
            const float at = state.prim.fst ? static_cast<float>(g0.v) / 16.0f : g0.t;
            const float bs = corner.s;
            const float bt = corner.t;
            const float x0 = std::min(ax, bx), x1 = std::max(ax, bx);
            const float y0 = std::min(ay, by), y1 = std::max(ay, by);
            const float s0 = (ax <= bx) ? as : bs;
            const float s1 = (ax <= bx) ? bs : as;
            const float t0 = (ay <= by) ? at : bt;
            const float t1 = (ay <= by) ? bt : at;

            const size_t base = vertices.size();
            vertices.resize(base + 6u);
            GsGpuVertex &a = vertices[base];
            GsGpuVertex &b = vertices[base + 1u];
            GsGpuVertex &c = vertices[base + 2u];
            GsGpuVertex &d = vertices[base + 5u];
            a = corner; a.x = x0; a.y = y0; a.s = s0; a.t = t0;
            b = a; b.x = x1; b.s = s1;
            c = b; c.y = y1; c.t = t1;
            d = a; d.y = y1; d.t = t1;
            vertices[base + 3u] = a;
            vertices[base + 4u] = c;
            break;
        }
        default:
            break;
        }
    }

    // -----------------------------------------------------------------
    // Batching
    // -----------------------------------------------------------------

    SDL_GPUTexture *feedbackTextureFor(uint32_t width, uint32_t height, std::string &error) {
        for (const FeedbackTexture &feedback : feedbackTextures)
            if (feedback.width == width && feedback.height == height)
                return feedback.texture;
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = width;
        info.height = height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        SDL_GPUTexture *texture = SDL_CreateGPUTexture(device.handle(), &info);
        if (!texture) {
            error = std::string("SDL_CreateGPUTexture(feedback): ") + SDL_GetError();
            return nullptr;
        }
        feedbackTextures.push_back({width, height, texture});
        return texture;
    }

    // Copies a surface into its snapshot texture as part of a flush, after
    // the batches recorded before it.
    SDL_GPUTexture *recordSnapshot(SDL_GPUCommandBuffer *commands, const GsSurface &surface) {
        const uint32_t width = surface.width * surface.scale, height = surface.height * surface.scale;
        std::string error;
        SDL_GPUTexture *snapshot = feedbackTextureFor(width, height, error);
        if (!snapshot) {
            setError(std::move(error));
            return nullptr;
        }
        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
        if (!copy) {
            setError(std::string("SDL_BeginGPUCopyPass(snapshot): ") + SDL_GetError());
            return nullptr;
        }
        SDL_GPUTextureLocation source{}, destination{};
        source.texture = surface.texture;
        destination.texture = snapshot;
        SDL_CopyGPUTextureToTexture(copy, &source, &destination, width, height, 1u, true);
        SDL_EndGPUCopyPass(copy);
        ++stats.feedbackCopies;
        return snapshot;
    }

    SDL_GPUTexture *snapshotFeedback(GsSurface &surface, std::string &error,
                                     const FeedbackPadding &padding, CommandBuffer &ownedCommands) {
        if (!flushDraws())
            return nullptr;
        if (targets->lazyPageSyncCapable(surface) &&
            targets->needsPageSync(surface, surface.pages)) {
            SDL_GPUCommandBuffer *sync = SDL_AcquireGPUCommandBuffer(device.handle());
            if (!sync) {
                error = std::string("SDL_AcquireGPUCommandBuffer(feedback sync): ") + SDL_GetError();
                return nullptr;
            }
            targets->beginPatchRecording(sync);
            bool ok = targets->syncSurfacePages(surface, surface.pages, error, sync, true);
            if (ok)
                ok = targets->recordPendingPatches(sync, error);
            targets->endPatchRecording();
            if (ok) {
                if (!SDL_SubmitGPUCommandBuffer(sync)) {
                    error = std::string("SDL_SubmitGPUCommandBuffer(feedback sync): ") + SDL_GetError();
                    ok = false;
                }
            } else {
                SDL_CancelGPUCommandBuffer(sync);
            }
            if (!ok)
                return nullptr;
        }
        if (!targets->refresh(surface, error))
            return nullptr;
        // Padding regions are in GS pixels; an upscaled snapshot holds each
        // of them as a scale x scale block, like the target's own pixels.
        const uint32_t scale = std::max(surface.scale, 1u);
        const uint32_t sourceWidth = surface.width * scale;
        const uint32_t sourceHeight = surface.height * scale;
        uint32_t width = sourceWidth, height = sourceHeight, uploadBytes = 0u;
        GsPageSet tailPages;
        for (const auto &region : padding.uploads) {
            width = std::max(width, region.x1 * scale);
            height = std::max(height, region.y1 * scale);
            uploadBytes += (region.width() * region.height() * scale * scale * 4u + 255u) & ~255u;
            gsMarkPages(tailPages, surface.base, surface.bufferWidth, surface.psm,
                        region.width(), region.height(), region.x0, region.y0);
        }
        const auto releaseUpload = [&](SDL_GPUTransferBuffer *buffer) {
            SDL_ReleaseGPUTransferBuffer(device.handle(), buffer);
        };
        std::unique_ptr<SDL_GPUTransferBuffer, decltype(releaseUpload)> upload(nullptr, releaseUpload);
        if (uploadBytes != 0u) {
            if (!targets->resolve(tailPages, error)) return nullptr;
            SDL_GPUTransferBufferCreateInfo info{};
            info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
            info.size = uploadBytes;
            upload.reset(SDL_CreateGPUTransferBuffer(device.handle(), &info));
            if (!upload) {
                error = std::string("SDL_CreateGPUTransferBuffer(feedback tail): ") + SDL_GetError();
                return nullptr;
            }
            auto *mapped = static_cast<uint8_t *>(SDL_MapGPUTransferBuffer(device.handle(), upload.get(), false));
            if (!mapped) {
                error = std::string("SDL_MapGPUTransferBuffer(feedback tail): ") + SDL_GetError();
                return nullptr;
            }
            uint32_t offset = 0u;
            std::vector<uint32_t> wide;
            for (const auto &region : padding.uploads) {
                auto *pixels = reinterpret_cast<uint32_t *>(mapped + offset);
                const uint32_t rowPixels = region.width() * scale;
                wide.resize(rowPixels);
                for (uint32_t y = region.y0; y < region.y1; ++y) {
                    uint32_t *row = pixels + static_cast<size_t>(y - region.y0) * scale * rowPixels;
                    for (uint32_t x = region.x0; x < region.x1; ++x) {
                        uint32_t color = vram.read(surface.psm, surface.base, surface.bufferWidth, x, y);
                        if (surface.psm != GS_PSM_CT32) {
                            const uint32_t r = color & 31u, g = (color >> 5u) & 31u, b = (color >> 10u) & 31u;
                            color = ((r << 3u) | (r >> 2u)) | (((g << 3u) | (g >> 2u)) << 8u) |
                                    (((b << 3u) | (b >> 2u)) << 16u) | ((color & 0x8000u) << 16u);
                        }
                        for (uint32_t sx = 0u; sx < scale; ++sx)
                            wide[(x - region.x0) * scale + sx] = color;
                    }
                    // Built aside and only written out: the upload buffer is
                    // write-combined, and reading a row back out of it is slow.
                    for (uint32_t sy = 0u; sy < scale; ++sy)
                        std::memcpy(row + static_cast<size_t>(sy) * rowPixels, wide.data(), rowPixels * 4u);
                }
                offset += (region.width() * region.height() * scale * scale * 4u + 255u) & ~255u;
            }
            SDL_UnmapGPUTransferBuffer(device.handle(), upload.get());
        }
        SDL_GPUTexture *feedbackTexture = feedbackTextureFor(width, height, error);
        if (!feedbackTexture)
            return nullptr;
        ownedCommands.reset(SDL_AcquireGPUCommandBuffer(device.handle()));
        SDL_GPUCommandBuffer *commands = ownedCommands.get();
        if (!commands) {
            error = std::string("SDL_AcquireGPUCommandBuffer(feedback): ") + SDL_GetError();
            return nullptr;
        }
        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
        if (!copy) {
            error = std::string("SDL_BeginGPUCopyPass(feedback): ") + SDL_GetError();
            return nullptr;
        }
        SDL_GPUTextureLocation source{}, destination{};
        source.texture = surface.texture;
        destination.texture = feedbackTexture;
        // Cycle the complete snapshot so submitted draws retain their version.
        SDL_CopyGPUTextureToTexture(copy, &source, &destination, sourceWidth, sourceHeight, 1u, true);
        if (padding.rightColumn && sourceHeight > 32u * scale) {
            source.y = 32u * scale;
            destination.x = sourceWidth;
            SDL_CopyGPUTextureToTexture(copy, &source, &destination, scale, sourceHeight - 32u * scale, 1u, false);
        }
        if (upload) {
            uint32_t offset = 0u;
            for (const auto &region : padding.uploads) {
                if (region.empty()) continue;
                SDL_GPUTextureTransferInfo from{};
                from.transfer_buffer = upload.get();
                from.offset = offset;
                from.pixels_per_row = region.width() * scale;
                from.rows_per_layer = region.height() * scale;
                SDL_GPUTextureRegion to{};
                to.texture = feedbackTexture;
                to.x = region.x0 * scale;
                to.y = region.y0 * scale;
                to.w = region.width() * scale;
                to.h = region.height() * scale;
                to.d = 1u;
                // The preceding copy already cycled the snapshot's storage.
                SDL_UploadToGPUTexture(copy, &from, &to, false);
                offset += (region.width() * region.height() * scale * scale * 4u + 255u) & ~255u;
            }
        }
        SDL_EndGPUCopyPass(copy);
        ++stats.feedbackCopies;
        return feedbackTexture;
    }

    void submit(const GSPrimitiveBatch &batch) {
        ProfTimer ptSubmit(*this, profNanos, kProfSubmit);
        struct SubmitFlag {
            bool &flag;
            SubmitFlag(bool &f) : flag(f) { flag = true; }
            ~SubmitFlag() { flag = false; }
        } submitFlag{inSubmit};
        const SubmitTraceFlags &trace = submitTraceFlags();
        ++stats.primitivesSubmitted;
        noteTransferInterrupted();
        if (!device.valid() || !vram.attached() || batch.vertexCount == 0u)
            return;

        const GSDrawState &state = batch.state;
        const GSContext &context = state.context;
        if (context.scissor.x0 > context.scissor.x1 ||
            context.scissor.y0 > context.scissor.y1)
            return;
        if (!gsIsColorFramePsm(context.frame.psm))
            return;
        const GsRegion written = primitiveBounds(batch);
        if (const char *skipSpec = trace.skipTex0)
        {
            static uint32_t sSkipIds[16] = {};
            static uint32_t sSkipCount = 0u;
            static bool sSkipParsed = false;
            if (!sSkipParsed)
            {
                sSkipParsed = true;
                const char *p = skipSpec;
                while (*p != '\0' && sSkipCount < 16u)
                {
                    char *end = nullptr;
                    const unsigned long id = std::strtoul(p, &end, 0);
                    if (end == p)
                        break;
                    sSkipIds[sSkipCount++] = static_cast<uint32_t>(id);
                    p = (*end == ',') ? end + 1 : end;
                }
            }
            for (uint32_t i = 0u; i < sSkipCount; ++i)
            {
                if (sSkipIds[i] == context.tex0.tbp0)
                {
                    static uint32_t sSkipped = 0u;
                    if ((++sSkipped % 2000u) == 0u)
                        std::fprintf(stderr, "[skiptex] skipped %u draws (tbp0=%u)\n", sSkipped,
                                     context.tex0.tbp0);
                    return;
                }
            }
        }
        // TOL_TRACE_MOVIECOPY=1: the display half of the ordering trace (see gs_frontend's IMAGE hook).
        // Logs the scene-page draws (224/280) and the scene->0 copy strips so the interleaving of
        // IMG (movie texture), DRAW (movie quad into the scene page) and COPY is visible in log order.
        if (trace.movieCopy != nullptr)
        {
            const bool copyStrip = context.frame.fbp == 0u && state.prim.tme != 0u &&
                                   (context.tex0.tbp0 == 8960u || context.tex0.tbp0 == 7168u);
            const bool sceneDraw = (context.frame.fbp == 224u || context.frame.fbp == 280u) &&
                                   state.prim.tme != 0u;
            if (copyStrip || sceneDraw)
            {
                static uint32_t sMovieCopyDraws = 0u;
                if (sMovieCopyDraws < 20000u)
                {
                    ++sMovieCopyDraws;
                    const GSVertex &mv0 = batch.vertices[0];
                    std::fprintf(stderr,
                                 "[mcopy] %s #%u fbp=%u tbp0=%u psm=%u type=%d written=[%u,%u..%u,%u] "
                                 "v0=(%.1f,%.1f)\n",
                                 copyStrip ? "COPY" : "DRAW", sMovieCopyDraws, context.frame.fbp,
                                 context.tex0.tbp0, context.tex0.psm, static_cast<int>(state.prim.type),
                                 written.x0, written.y0, written.x1, written.y1, mv0.x, mv0.y);
                }
            }
        }
        if (written.empty())
        {
            // TOL_TRACE_GSPRIM_EMPTY=1: a batch reaching this point is dropped silently, which hides real
            // guest draws whose quad is degenerate or lands fully outside the scissor. Prints the geometry
            // so a zero-width/zero-height sprite is distinguishable from a culled one.
            if (trace.gsPrimEmpty != nullptr)
            {
                static uint32_t sEmptyLogged = 0u;
                // Report the textured drops first: during the logo cards the interesting question is
                // whether the card's textured tristrips are culled, not whether the tiled black clear that
                // lies outside the scissor is (it legitimately is).
                if (state.prim.tme != 0 && sEmptyLogged < 200u)
                {
                    ++sEmptyLogged;
                    const GSVertex &ev0 = batch.vertices[0];
                    const GSVertex &ev1 = batch.vertices[batch.vertexCount > 1u ? 1u : 0u];
                    std::fprintf(stderr,
                                 "[gsempty] #%u verts=%u fbp=%u | type=%d tme=%d abe=%d | tex tbp0=%u psm=%u "
                                 "| rgba0=%u,%u,%u,%u rgba1=%u,%u,%u,%u | v0=(%.2f,%.2f) v1=(%.2f,%.2f) "
                                 "uv0=%u,%u uv1=%u,%u | scissor=[%d,%d..%d,%d]\n",
                                 sEmptyLogged, batch.vertexCount, context.frame.fbp,
                                 static_cast<int>(state.prim.type), state.prim.tme ? 1 : 0,
                                 state.prim.abe ? 1 : 0, context.tex0.tbp0, context.tex0.psm,
                                 ev0.r, ev0.g, ev0.b, ev0.a, ev1.r, ev1.g, ev1.b, ev1.a,
                                 ev0.x, ev0.y, ev1.x, ev1.y, ev0.u, ev0.v, ev1.u, ev1.v,
                                 context.scissor.x0, context.scissor.y0, context.scissor.x1,
                                 context.scissor.y1);
                }
            }
            return;
        }

        // ATST=NEVER line primitives are the offscreen debug-grid strokes
        // (target page 336 at FBW 8). Skipping them avoids acquiring a second
        // view over that target for content that is not shown.
        {
            const GsTestState lineTest = gsDecodeTest(context.test);
            if (state.prim.type == GS_PRIM_LINE && lineTest.alphaTestEnabled &&
                lineTest.alphaTest == kAlphaNever)
                return;
        }

        const uint32_t neededWidth = static_cast<uint32_t>(context.scissor.x1) + 1u;
        const uint32_t neededHeight = static_cast<uint32_t>(context.scissor.y1) + 1u;

        std::string error;
        GsSurface *color = nullptr;
        {
            ProfTimer pt(*this, profNanos, kProfAcquire);
            color = acquireColor(context, neededWidth, neededHeight, error);
        }
        if (!color) {
            setError(std::move(error));
            return;
        }

        {
            static const bool sOddTrace = tol::env::present("TOL_TRACE_ODD");
            if (sOddTrace) {
                static uint32_t sOddLogs = 0u;
                static bool sOddSeen[512] = {};
                const uint32_t fbpOdd = color->base >> 5u;
                if (fbpOdd != 224u && fbpOdd != 280u && fbpOdd != 508u && fbpOdd != 509u &&
                    fbpOdd != 336u && fbpOdd != 0u && watch::frameNumber() > 6000u &&
                    !sOddSeen[fbpOdd & 511u] && sOddLogs < 48u) {
                    sOddSeen[fbpOdd & 511u] = true;
                    ++sOddLogs;
                    const GSVertex &ov0 = batch.vertices[0];
                    const GSVertex &ov1 = batch.vertices[batch.vertexCount > 1u ? 1u : 0u];
                    std::fprintf(stderr,
                                 "[odd] #%u fr=%u fbp=%u %ux%u type=%d verts=%u tme=%d abe=%d "
                                 "test=0x%llX alpha=0x%llX tbp0=%u psm=%u cbp=%u | "
                                 "v0=(%.1f,%.1f) v1=(%.1f,%.1f) wr=[%u,%u..%u,%u] "
                                 "sc=%d,%d %dx%d\n",
                                 sOddLogs, watch::frameNumber(), fbpOdd, color->width,
                                 color->height, static_cast<int>(state.prim.type),
                                 batch.vertexCount, state.prim.tme ? 1 : 0, state.prim.abe ? 1 : 0,
                                 static_cast<unsigned long long>(context.test),
                                 static_cast<unsigned long long>(context.alpha),
                                 context.tex0.tbp0, context.tex0.psm, context.tex0.cbp, ov0.x,
                                 ov0.y, ov1.x, ov1.y, written.x0, written.y0, written.x1,
                                 written.y1, context.scissor.x0, context.scissor.y0,
                                 context.scissor.x1 - context.scissor.x0 + 1u,
                                 context.scissor.y1 - context.scissor.y0 + 1u);
                }
            }
        }
        // Consecutive primitives from one mesh or sprite tile carry identical
        // GS state. Reuse the resolved views, texture binding, pipeline and
        // uniforms from the previous submission and only merge this primitive's
        // vertices and written pages. Every backend mutation that can change a
        // binding, target or pending queue invalidates the cache; pending
        // writes that overlap the sampled texture fall back to the full path.
        // The full path folds a single alpha shared by every vertex into the
        // constant blend factor. That factor depends on the primitive's vertex
        // alpha, which is not part of GSDrawState: a tint quad followed by a
        // black fade quad has the same state but needs a different factor.
        int vertexFixedAlpha = -1;
        {
            const GsAlphaState candidateAlpha = gsDecodeAlpha(context.alpha);
            if (!device.framebufferFetch() && state.prim.abe &&
                candidateAlpha.c == kBlendAlphaSource &&
                (!state.prim.tme || !context.tex0.tcc)) {
                const uint8_t a = batch.vertices[batch.vertexCount - 1u].a;
                const bool constant = !state.prim.iip || state.prim.type == GS_PRIM_SPRITE ||
                    std::all_of(batch.vertices.begin(), batch.vertices.begin() + batch.vertexCount,
                                [a](const GSVertex &v) { return v.a == a; });
                if (constant && a <= 0x80u)
                    vertexFixedAlpha = static_cast<int>(a);
            }
        }
        const uint64_t submitEpoch = targets->mutationEpoch();
        {
        ProfTimer ptFast(*this, profNanos, kProfFast);
        int fastFail = -1;
        if (!submitCache.valid) fastFail = 0;
        else if (submitTraceActive()) fastFail = 1;
        else if (submitCache.color != color) fastFail = 2;
        else if (submitCache.epoch != submitEpoch) fastFail = 3;
        else if (preparedColor != color || preparedColorEpoch != submitEpoch) fastFail = 4;
        else if (streamPrepareSurface != nullptr) fastFail = 5;
        else if (!submitCache.draw.deferredExpand &&
                 !(submitCache.draw.indexedTarget &&
                   (pendingPages & submitCache.clutPages).none()) &&
                 (pendingPages & submitCache.guardPages).any()) {
            fastFail = 6;
        }
        else if (!(vertexFixedAlpha < 0
                 ? !submitCache.vertexAlphaFixed
                 : (submitCache.vertexAlphaFixed &&
                    submitCache.vertexAlphaFix == static_cast<uint8_t>(vertexFixedAlpha)))) fastFail = 7;
        else if (std::memcmp(&submitCache.state, &state, sizeof(GSDrawState)) != 0) fastFail = 8;
        else if (submitCache.draw.snapshot || submitCache.draw.feedback) fastFail = 9;
        if (fastFail == -1)
        {
            // Common case: a run of non-alpha, non-DATE primitives with the
            // same state. The resolved batch at the back of the queue already
            // carries this exact state, so skip the second state comparison
            // and the full DrawBatch copy and merge directly.
            const DrawBatch &cached = submitCache.draw;
            if (!submitCache.alphaPass && !cached.dateTest && !cached.snapshot &&
                !cached.feedback) {
                GsPageSet writtenPages;
                gsMarkPages(writtenPages, color->base, color->bufferWidth, color->psm,
                            written.width(), written.height(), written.x0, written.y0);
                if (!targets->touchesDepth(writtenPages)) {
                    index8::Hazard deferredHazard;
                    bool hazardValid = false;
                    if (cached.deferredExpand) {
                        if ((writtenPages & submitCache.deferredSourcePages).none()) {
                            hazardValid = true;
                        } else {
                            DrawBatch temp = cached;
                            temp.written = written;
                            temp.writtenPages = writtenPages;
                            temp.overwritten = {};
                            temp.prepareColor = false;
                            deferredHazard = computeT8Hazard(batch, temp);
                            hazardValid = deferredHazard.valid;
                        }
                    }
                    const bool canMerge =
                        !batches.empty() &&
                        (!cached.deferredExpand ||
                         (batches.back().t8HazardValid && hazardValid &&
                          !index8::intersects(batches.back().t8Hazard,
                                              deferredHazard.sample)));
                    if (canMerge) {
                        ++dbgFastMerge;
                        const uint32_t firstVertex = static_cast<uint32_t>(vertices.size());
                        appendPrimitive(batch, submitCache.offsetX, submitCache.offsetY,
                                        submitCache.depthScale);
                        const uint32_t addedVertices =
                            static_cast<uint32_t>(vertices.size()) - firstVertex;
                        if (addedVertices == 0u)
                            return;
                        ++stats.primitivesDrawn;
                        stats.trianglesDrawn += addedVertices / 3u;
                        if (state.prim.tme)
                            ++stats.texturedPrimitives;
                        DrawBatch &back = batches.back();
                        back.vertexCount += addedVertices;
                        back.written.merge(written);
                        back.writtenPages |= writtenPages;
                        if (cached.indexedTarget) {
                            // The indexed texel pages (not the CT32 view's
                            // geometry) are what the draw samples from the live
                            // source view, so flush syncs exactly those.
                            back.samplePages |= submitCache.deferredSourcePages;
                        } else if (cached.source && targets->lazyPageSyncCapable(*cached.source)) {
                            GsRegion coverage;
                            if (samplesFitSurface(batch, *cached.source, &coverage) &&
                                !coverage.empty()) {
                                GsPageSet pages;
                                gsMarkPages(pages, cached.source->base,
                                            cached.source->bufferWidth, cached.source->psm,
                                            coverage.width(), coverage.height(), coverage.x0,
                                            coverage.y0);
                                back.samplePages |= pages;
                            } else {
                                back.samplePages |= cached.source->pages;
                            }
                        }
                        if (cached.deferredExpand) {
                            for (size_t w = 0u; w < 8u; ++w)
                                back.t8Hazard[w] |= deferredHazard.write[w];
                        }
                        if (cached.deferredExpand)
                            notePending(state, {}, color, writtenPages, true);
                        else
                            notePending(state, drawnPixels(batch, *color), color, writtenPages);
                        return;
                    }
                }
            }
            fastFail = 10;
            DrawBatch draw = submitCache.draw;
            draw.written = written;
            gsMarkPages(draw.writtenPages, color->base, color->bufferWidth, color->psm,
                        written.width(), written.height(), written.x0, written.y0);
            // The cached coverage belongs to the primitive that first built the
            // cache. This primitive can sample different pages of the same live
            // source texture, so recompute the pages lazy sync must pull before
            // the new batch runs.
            if (draw.source && !draw.indexedTarget && targets->lazyPageSyncCapable(*draw.source)) {
                GsRegion coverage;
                if (samplesFitSurface(batch, *draw.source, &coverage) && !coverage.empty()) {
                    GsPageSet pages;
                    gsMarkPages(pages, draw.source->base, draw.source->bufferWidth,
                                draw.source->psm, coverage.width(), coverage.height(),
                                coverage.x0, coverage.y0);
                    draw.samplePages = pages;
                } else {
                    draw.samplePages = draw.source->pages;
                }
            }
            draw.overwritten = opaqueSpriteBounds(batch, *color, submitCache.test);
            draw.prepareColor = false;
            if (!targets->touchesDepth(draw.writtenPages))
            {
                const bool alphaPass = submitCache.alphaPass;
                index8::Hazard deferredHazard;
                if (draw.deferredExpand && !alphaPass) {
                    if ((draw.writtenPages & submitCache.deferredSourcePages).none()) {
                        deferredHazard.valid = true;
                    } else {
                        deferredHazard = computeT8Hazard(batch, draw);
                    }
                }
                draw.t8Hazard = deferredHazard.write;
                draw.t8HazardValid = draw.deferredExpand && !alphaPass && deferredHazard.valid;
                DrawBatch alphaDraw;
                if (alphaPass)
                {
                    alphaDraw = submitCache.alpha;
                    alphaDraw.written = draw.written;
                    alphaDraw.writtenPages = draw.writtenPages;
                    alphaDraw.prepareColor = false;
                    alphaDraw.overwritten = {};
                    alphaDraw.snapshot = false;
                }
                const size_t open = batches.size();
                const bool merged = alphaPass
                    ? (!draw.dateTest && open >= 2u &&
                       batches[open - 2u].sameStateAs(draw) &&
                       batches[open - 1u].sameStateAs(alphaDraw))
                    : (open >= 1u && batches.back().sameStateAs(draw) &&
                       dateMergeSafe(batches.back(), draw) &&
                       (!draw.deferredExpand ||
                        (batches.back().t8HazardValid && deferredHazard.valid &&
                         !index8::intersects(batches.back().t8Hazard, deferredHazard.sample))));
                if (merged)
                {
                    ++profFastHits;
                    ++dbgSlowMerge;
                    const uint32_t firstVertex = static_cast<uint32_t>(vertices.size());
                    {
                        appendPrimitive(batch, submitCache.offsetX, submitCache.offsetY,
                                        submitCache.depthScale);
                    }
                    const uint32_t addedVertices =
                        static_cast<uint32_t>(vertices.size()) - firstVertex;
                    if (addedVertices == 0u)
                        return;
                    ++stats.primitivesDrawn;
                    stats.trianglesDrawn += addedVertices / 3u;
                    if (state.prim.tme)
                        ++stats.texturedPrimitives;
                    const GsRegion exactDrawn = drawnPixels(batch, *color);
                    if (alphaPass)
                    {
                        for (size_t index = open - 2u; index < open; ++index)
                        {
                            batches[index].vertexCount += addedVertices;
                            batches[index].written.merge(draw.written);
                            batches[index].writtenPages |= draw.writtenPages;
                        }
                    }
                    else
                    {
                        batches.back().vertexCount += addedVertices;
                        batches.back().written.merge(draw.written);
                        batches.back().writtenPages |= draw.writtenPages;
                        if (draw.source && targets->lazyPageSyncCapable(*draw.source)) {
                            GsRegion coverage;
                            if (samplesFitSurface(batch, *draw.source, &coverage) &&
                                !coverage.empty()) {
                                GsPageSet pages;
                                gsMarkPages(pages, draw.source->base, draw.source->bufferWidth,
                                            draw.source->psm, coverage.width(),
                                            coverage.height(), coverage.x0, coverage.y0);
                                batches.back().samplePages |= pages;
                            } else {
                                batches.back().samplePages |= draw.source->pages;
                            }
                        }
                        markDateMask(draw);
                        if (draw.deferredExpand)
                        {
                            for (size_t w = 0u; w < 8u; ++w)
                                batches.back().t8Hazard[w] |= deferredHazard.write[w];
                        }
                    }
                    notePending(state, draw.deferredExpand ? GsRegion{} : exactDrawn,
                                draw.color, draw.writtenPages, draw.deferredExpand);
                    return;
                }
            }
        }
        (void)fastFail;
        if (fastFail >= 0 && fastFail < 16) ++dbgFail[fastFail];
        ++profSlowCalls;
        }

        // TOL_TRACE_CARD=1: the startup card panel (page 224, tbp0 14976) per draw with its frame stamp,
        // colour/alpha and vertices. The card's alpha is the guest fade value, so this shows whether the
        // fade completes and how many presented frames it is visible for.
        //
        // TOL_CARD_ALPHA=1 is a diagnostic clamp applied in GS::vertexKick (gs_frontend.cpp), where the
        // vertex queue is mutable. It is default-off: the stale card alpha was a symptom of the macro-mode
        // vlqi/vsqi EE-address bug (fixed in tol_overrides.cpp), and the guest fade now reaches 0x80 on
        // its own. Only the exact card binding is touched (PSMT8 tbw=8 tw=9 th=9).
        const bool cardPanel = context.frame.fbp == 224u && state.prim.tme != 0 &&
                               context.tex0.tbp0 == 14976u && context.tex0.psm == 19u &&
                               context.tex0.tbw == 8u && context.tex0.tw == 9u && context.tex0.th == 9u;
        if (cardPanel && trace.card != nullptr)
        {
            static uint32_t sCardDraws = 0u;
            static uint32_t sLastFrame = 0xFFFFFFFFu, sLastAlpha = 0xFFFFFFFFu;
            static uint32_t sCardLines = 0u;
            ++sCardDraws;
            const GSVertex &cv0 = batch.vertices[0];
            const GSVertex &cv1 = batch.vertices[batch.vertexCount > 1u ? 1u : 0u];
            const uint32_t cardFrame = watch::frameNumber();
            if ((cardFrame != sLastFrame || cv0.a != sLastAlpha) && sCardLines < 160u)
            {
                sLastFrame = cardFrame;
                sLastAlpha = cv0.a;
                ++sCardLines;
                std::fprintf(stderr,
                             "[card] #%u frame=%u draws=%u type=%d verts=%u rgba0=%u,%u,%u,%u rgba1=%u,%u,%u,%u "
                             "v0=(%.1f,%.1f) v1=(%.1f,%.1f) written=[%u,%u..%u,%u] psm=%u tw=%u th=%u\n",
                             sCardLines, cardFrame, sCardDraws, static_cast<int>(state.prim.type),
                             batch.vertexCount, cv0.r, cv0.g, cv0.b, cv0.a, cv1.r, cv1.g, cv1.b, cv1.a,
                             cv0.x, cv0.y, cv1.x, cv1.y, written.x0, written.y0, written.x1, written.y1,
                             context.tex0.psm, context.tex0.tw, context.tex0.th);
            }
        }
        // TOL_TRACE_GSORDER=1: per-frame ordering. Page 224 (base 7168) is both a draw target and the texture the
        // composite sprites sample, and the composite reads black - so either the fills come after the composite
        // (ordering/timing) or the fills themselves render nothing. Every event carries the running counts, and a
        // fill also prints its own primitive so "filled but still black" can be judged without another run.
        if (trace.gsOrder != nullptr) {
            static uint32_t sSeq = 0u, sFills = 0u, sComps = 0u;
            const bool fill = (context.frame.fbp == 224u);
            // Any textured draw: the display copy sources a different page per phase (224 early, 280 once the
            // scene starts), and the title's own artwork is textured too, so logging only tbp0==7168 hid both.
            const bool composite = (state.prim.tme != 0);
            if (fill) ++sFills;
            if (composite) ++sComps;
            if (fill || composite) {
                ++sSeq;
                static uint32_t sFillTextured = 0u, sFillColored = 0u;
                if (fill) {
                    if (state.prim.tme != 0)
                        ++sFillTextured;
                    if ((batch.vertices[0].r | batch.vertices[0].g | batch.vertices[0].b) != 0u)
                        ++sFillColored;
                }
                if (sSeq <= 24u || (sSeq % 200u) == 0u)
                {
                    const GSVertex &v0 = batch.vertices[0];
                    const GSVertex &v1 = batch.vertices[batch.vertexCount > 1u ? 1u : 0u];
                    // A flat-shaded sprite takes its colour from the second vertex, so print both: a
                    // black v0 with a white v1 still draws white, and misreading that looks like "the
                    // guest draws black".
                    std::fprintf(stderr,
                                 "[gsorder] #%u %s target=%u tbp0=%u tme=%d iip=%d tcc=%d tfx=%d "
                                 "rgba0=%u,%u,%u,%u rgba1=%u,%u,%u,%u "
                                 "adj=(%.0f,%.0f) written=[%u,%u..%u,%u] fills=%u comps=%u fillTex=%u fillRGB=%u\n",
                                 sSeq, fill ? "FILL224" : "COMPOSITE", context.frame.fbp, context.tex0.tbp0,
                                 state.prim.tme ? 1 : 0, state.prim.iip ? 1 : 0, context.tex0.tcc, context.tex0.tfx,
                                 v0.r, v0.g, v0.b, v0.a, v1.r, v1.g, v1.b, v1.a,
                                 v0.x - context.xyoffset.ofx / 16.0f, v0.y - context.xyoffset.ofy / 16.0f, written.x0,
                                 written.y0, written.x1, written.y1, sFills, sComps, sFillTextured, sFillColored);
                }
            }
        }
        // TOL_DUMP_VRAM_DRAWS=<n[,n...]> + TOL_DUMP_VRAM_PATH=<prefix>: write the live 4 MB GS VRAM at exact
        // draw indices (absolute, per process). A frame-number trigger cannot be aimed at a phase whose wall
        // time moves by 3x between runs; a draw index from TOL_TRACE_GSDRAWS can.
        if (const char *drawSpec = trace.dumpVramDraws)
        {
            static uint32_t sDrawSeq = 0u;
            static char sDone[64] = {};
            static uint32_t sSpecCount = 0u;
            static uint32_t sSpecs[64] = {};
            static bool sParsed = false;
            if (!sParsed)
            {
                sParsed = true;
                const char *p = drawSpec;
                while (*p != '\0' && sSpecCount < 64u)
                {
                    char *end = nullptr;
                    const unsigned long want = std::strtoul(p, &end, 0);
                    if (end == p)
                        break;
                    sSpecs[sSpecCount++] = static_cast<uint32_t>(want);
                    p = (*end == ',') ? end + 1 : end;
                }
            }
            ++sDrawSeq;
            for (uint32_t i = 0u; i < sSpecCount; ++i)
            {
                if (sDone[i] == 0 && sSpecs[i] == sDrawSeq)
                {
                    sDone[i] = 1;
                    const char *prefix = trace.dumpVramPath;
                    if (prefix == nullptr || *prefix == '\0')
                        prefix = "logs/vram_draw";
                    char path[512];
                    std::snprintf(path, sizeof(path), "%s_d%u.bin", prefix, sDrawSeq);
                    if (std::FILE *fp = std::fopen(path, "wb"))
                    {
                        std::fwrite(vram.data(), 1u, vram.size(), fp);
                        std::fclose(fp);
                        std::fprintf(stderr,
                                     "[vramdraw] draw=%u -> %s (%u bytes) | this draw: fbp=%u tme=%d "
                                     "type=%d tbp0=%u psm=%u\n",
                                     sDrawSeq, path, vram.size(), context.frame.fbp,
                                     state.prim.tme ? 1 : 0, static_cast<int>(state.prim.type),
                                     context.tex0.tbp0, context.tex0.psm);
                    }
                }
            }
        }
        // TOL_DUMP_VRAM_AFTER=<seconds> + TOL_DUMP_VRAM_PATH=<prefix>: write the live 4 MB GS VRAM once,
        // on the first draw at or after that wall-clock time. Diagnostic only.
        if (const char *afterSpec = trace.dumpVramAfter)
        {
            static bool sDone = false;
            static const double sAfter = std::atof(afterSpec);
            static const auto sStart = std::chrono::steady_clock::now();
            if (!sDone)
            {
                const double elapsed =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - sStart).count();
                if (elapsed >= sAfter)
                {
                    sDone = true;
                    settleAll();
                    const char *prefix = trace.dumpVramPath;
                    if (prefix == nullptr || *prefix == '\0')
                        prefix = "logs/vram_after";
                    char path[512];
                    std::snprintf(path, sizeof(path), "%s.bin", prefix);
                    if (std::FILE *fp = std::fopen(path, "wb"))
                    {
                        std::fwrite(vram.data(), 1u, vram.size(), fp);
                        std::fclose(fp);
                        std::fprintf(stderr,
                                     "[vramafter] t=%.1f draw fbp=%u tbp0=%u psm=%u -> %s\n", elapsed,
                                     context.frame.fbp, context.tex0.tbp0, context.tex0.psm, path);
                    }
                }
            }
        }
        // TOL_DUMP_VRAM_ONTEX0=<tbp0> + TOL_DUMP_VRAM_PATH=<prefix>: write the live 4 MB GS VRAM the first
        // time a draw binds this texture page. Frame-number triggers cannot be aimed at a phase that moves
        // by 3x between runs; a TEX0 bind is an exact milestone. Also prints the full TEX0 and the draw's
        // destination so the dump can be interpreted later.
        if (const char *onTex0 = trace.dumpVramOnTex0)
        {
            static bool sDumped = false;
            if (!sDumped && context.tex0.tbp0 == std::strtoul(onTex0, nullptr, 0))
            {
                sDumped = true;
                const char *prefix = trace.dumpVramPath;
                if (prefix == nullptr || *prefix == '\0')
                    prefix = "logs/vram_ontx0";
                char path[512];
                std::snprintf(path, sizeof(path), "%s_%u.bin", prefix, context.tex0.tbp0);
                if (std::FILE *fp = std::fopen(path, "wb"))
                {
                    std::fwrite(vram.data(), 1u, vram.size(), fp);
                    std::fclose(fp);
                    std::fprintf(stderr,
                                 "[vramdump] tbp0=%u psm=%u tbw=%u tw=%u th=%u cbp=%u cpsm=%u csa=%u "
                                 "tcc=%d tfx=%d -> %s (%u bytes)\n",
                                 context.tex0.tbp0, context.tex0.psm, context.tex0.tbw, context.tex0.tw,
                                 context.tex0.th, context.tex0.cbp, context.tex0.cpsm, context.tex0.csa,
                                 context.tex0.tcc, context.tex0.tfx, path, vram.size());
                }
            }
        }
        // TOL_TRACE_TEXBIND=1: every distinct TEX0 binding that appears on a draw, in first-seen order, with
        // the destination page. This is the "which texture page is bound for what" census; it is what shows
        // whether the card's page is ever bound as a TEXTURED draw (as opposed to a clear).
        if (trace.texBind != nullptr)
        {
            struct BindKey { uint32_t tbp0, psm, cbp, cpsm, tbw, tw, th, fbp; uint32_t count; };
            static BindKey sBinds[256] = {};
            static uint32_t sBindCount = 0u;
            const GSTex0Reg &b0 = context.tex0;
            const uint32_t bFbp = context.frame.fbp;
            bool bKnown = false;
            for (uint32_t i = 0u; i < sBindCount; ++i)
                if (sBinds[i].tbp0 == b0.tbp0 && sBinds[i].psm == b0.psm &&
                    sBinds[i].fbp == bFbp && sBinds[i].tw == b0.tw && sBinds[i].th == b0.th)
                {
                    ++sBinds[i].count;
                    bKnown = true;
                    break;
                }
            if (!bKnown && sBindCount < 256u)
            {
                sBinds[sBindCount] = {b0.tbp0, b0.psm, b0.cbp, b0.cpsm, b0.tbw, b0.tw, b0.th, bFbp, 1u};
                ++sBindCount;
                std::fprintf(stderr,
                             "[texbind] #%u frame=%u fbp=%u | tbp0=%u psm=%u tbw=%u tw=%u th=%u cbp=%u cpsm=%u "
                             "csa=%u tcc=%d tfx=%d | tme=%d type=%d\n",
                             sBindCount, watch::frameNumber(), bFbp, b0.tbp0, b0.psm, b0.tbw, b0.tw, b0.th, b0.cbp, b0.cpsm,
                             b0.csa, b0.tcc, b0.tfx, state.prim.tme ? 1 : 0,
                             static_cast<int>(state.prim.type));
            }
        }
        // TOL_TRACE_DRAWS_AFTER=<seconds>: from that wall-clock second on, log the first occurrence of every
        // distinct draw key (full TEX0 + framebuffer + primitive state) with its geometry. Diagnostic only;
        // inert unless the variable is set. Useful to see title-era draws that reuse boot-era class keys.
        if (const char *drawAfterSpec = trace.drawsAfter)
        {
            static const double sAfterSec = std::atof(drawAfterSpec);
            static const auto sStart = std::chrono::steady_clock::now();
            static uint32_t sSeq = 0u;
            ++sSeq;
            const double elapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - sStart).count();
            if (elapsed >= sAfterSec)
            {
                struct DrawKey {
                    uint32_t fbp, fbw, fpsm, type, iip, tme, abe;
                    uint32_t tbp0, tbw, psm, tcc, tfx, cbp, cpsm, csa, tw, th;
                    uint32_t v0r, v0g, v0b, v0a;
                    uint32_t count;
                };
                static DrawKey sKeys[512] = {};
                static uint32_t sKeyCount = 0u;
                const GSVertex &k0 = batch.vertices[0];
                const GSVertex &k1 = batch.vertices[batch.vertexCount > 1u ? 1u : 0u];
                const GSTex0Reg &kt = context.tex0;
                bool kKnown = false;
                for (uint32_t i = 0u; i < sKeyCount; ++i)
                {
                    DrawKey &e = sKeys[i];
                    if (e.fbp == context.frame.fbp && e.fbw == context.frame.fbw &&
                        e.fpsm == context.frame.psm && e.type == static_cast<uint32_t>(state.prim.type) &&
                        e.tme == (state.prim.tme ? 1u : 0u) && e.abe == (state.prim.abe ? 1u : 0u) &&
                        e.tbp0 == kt.tbp0 && e.tbw == kt.tbw && e.psm == kt.psm && e.cbp == kt.cbp &&
                        e.cpsm == kt.cpsm && e.csa == kt.csa && e.tw == kt.tw && e.th == kt.th)
                    {
                        ++e.count;
                        kKnown = true;
                        break;
                    }
                }
                if (!kKnown && sKeyCount < 512u)
                {
                    DrawKey &e = sKeys[sKeyCount];
                    e = DrawKey{context.frame.fbp, context.frame.fbw, context.frame.psm,
                                static_cast<uint32_t>(state.prim.type), state.prim.iip ? 1u : 0u,
                                state.prim.tme ? 1u : 0u, state.prim.abe ? 1u : 0u,
                                kt.tbp0, kt.tbw, kt.psm, kt.tcc, kt.tfx, kt.cbp, kt.cpsm, kt.csa,
                                kt.tw, kt.th, k0.r, k0.g, k0.b, k0.a, 1u};
                    ++sKeyCount;
                    std::fprintf(stderr,
                                 "[draf%u] t=%.1f seq=%u fbp=%u fbw=%u fpsm=%u | type=%d iip=%u tme=%u abe=%u "
                                 "| tex tbp0=%u tbw=%u psm=%u tw=%u th=%u tcc=%d tfx=%d cbp=%u cpsm=%u csa=%u "
                                 "| rgba0=%u,%u,%u,%u rgba1=%u,%u,%u,%u | v0=(%.1f,%.1f) v1=(%.1f,%.1f) "
                                 "| written=[%u,%u..%u,%u] verts=%u\n",
                                 sKeyCount, elapsed, sSeq, e.fbp, e.fbw, e.fpsm,
                                 static_cast<int>(state.prim.type), e.iip, e.tme, e.abe,
                                 e.tbp0, e.tbw, e.psm, e.tw, e.th, kt.tcc, kt.tfx, e.cbp, e.cpsm, e.csa,
                                 e.v0r, e.v0g, e.v0b, e.v0a, k1.r, k1.g, k1.b, k1.a, k0.x, k0.y, k1.x, k1.y,
                                 written.x0, written.y0, written.x1, written.y1, batch.vertexCount);
                }
            }
        }
        // TOL_TRACE_GSDRAWS=1: report every distinct (framebuffer, tme, texture page) draw class the moment it
        // first appears, plus a periodic total. This answers two questions at once that the other probes cannot:
        //   - does anything ever draw INTO page 280 (the page the display copy reads)?
        //   - what full TEX0 does the one-per-frame display copy actually carry (it is TME=0 in this build)?
        if (trace.gsDraws != nullptr)
        {
            static uint32_t sDrawTotal = 0u;
            static uint32_t sClassCount = 0u;
            struct DrawClass { uint32_t fbp, tme, tbp0, type, psm, cbp; uint32_t count; };
            static DrawClass sClasses[512] = {};
            ++sDrawTotal;
            const uint32_t dFbp = context.frame.fbp;
            const uint32_t dTme = state.prim.tme ? 1u : 0u;
            const uint32_t dTbp = context.tex0.tbp0;
            const uint32_t dType = static_cast<uint32_t>(state.prim.type);
            const uint32_t dPsm = context.tex0.psm;
            const uint32_t dCbp = context.tex0.cbp;
            bool known = false;
            for (uint32_t i = 0u; i < sClassCount; ++i)
            {
                if (sClasses[i].fbp == dFbp && sClasses[i].tme == dTme && sClasses[i].tbp0 == dTbp &&
                    sClasses[i].type == dType && sClasses[i].psm == dPsm)
                {
                    known = true;
                    ++sClasses[i].count;
                    break;
                }
            }
            if (!known && sClassCount < 512u)
            {
                sClasses[sClassCount].fbp = dFbp;
                sClasses[sClassCount].tme = dTme;
                sClasses[sClassCount].tbp0 = dTbp;
                sClasses[sClassCount].type = dType;
                sClasses[sClassCount].psm = dPsm;
                sClasses[sClassCount].cbp = dCbp;
                sClasses[sClassCount].count = 1u;
                ++sClassCount;
                const GSTex0Reg &dt0 = context.tex0;
                const GSVertex &dv0 = batch.vertices[0];
                const GSVertex &dv1 = batch.vertices[batch.vertexCount > 1u ? 1u : 0u];
                std::fprintf(stderr,
                             "[gsdraw] NEW cl=%u frame=%u fbp=%u fbw=%u fpsm=%u | type=%d iip=%d tme=%u abe=%d "
                             "| tex tbp0=%u tbw=%u psm=%u tcc=%d tfx=%d cbp=%u cpsm=%u csa=%u "
                             "| rgba0=%u,%u,%u,%u rgba1=%u,%u,%u,%u | v0=(%.1f,%.1f) v1=(%.1f,%.1f) "
                             "| written=[%u,%u..%u,%u] verts=%u total=%u\n",
                             sClassCount, watch::frameNumber(), dFbp, context.frame.fbw, context.frame.psm,
                             static_cast<int>(state.prim.type), state.prim.iip ? 1 : 0, dTme,
                             state.prim.abe ? 1 : 0, dt0.tbp0, dt0.tbw, dt0.psm, dt0.tcc, dt0.tfx,
                             dt0.cbp, dt0.cpsm, dt0.csa,
                             dv0.r, dv0.g, dv0.b, dv0.a, dv1.r, dv1.g, dv1.b, dv1.a,
                             dv0.x, dv0.y, dv1.x, dv1.y,
                             written.x0, written.y0, written.x1, written.y1,
                             batch.vertexCount, sDrawTotal);
            }
            if ((sDrawTotal % 20000u) == 0u)
            {
                std::fprintf(stderr, "[gsdraw] total=%u classes=%u |", sDrawTotal, sClassCount);
                for (uint32_t i = 0u; i < sClassCount; ++i)
                    std::fprintf(stderr, " c%u(%u:%u/%u/%u)=%u", i + 1u, sClasses[i].fbp,
                                 sClasses[i].tme, sClasses[i].type, sClasses[i].tbp0, sClasses[i].count);
                std::fprintf(stderr, "\n");
            }
        }
        // TOL_TRACE_OSEQ=1: the draw half of the timeline (see gs_frontend's IMAGE hook). Logs the page-224
        // tiled clear and the 224->0 display copy with the same clock, so the two can be interleaved.
        if (trace.oseq != nullptr)
        {
            const bool oseqClear = (context.frame.fbp == 224u && state.prim.tme == 0 &&
                                    static_cast<int>(state.prim.type) == 4);
            const bool oseqCopy = (context.frame.fbp == 0u && state.prim.tme != 0 &&
                                   context.tex0.tbp0 == 7168u);
            if (oseqClear || oseqCopy ||
                (trace.oseq != nullptr && std::string(trace.oseq) == "2"))
            {
                static const auto sOseqDrawStart = std::chrono::steady_clock::now();
                static uint32_t sOseqDrawCount = 0u;
                const double oseqDrawNow =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - sOseqDrawStart).count();
                if (sOseqDrawCount < 400u)
                {
                    ++sOseqDrawCount;
                    std::fprintf(stderr, "[oseq] %.4f %s fbp=%u type=%d tme=%d tbp0=%u written=[%u,%u..%u,%u]\n",
                                 oseqDrawNow,
                                 oseqClear ? "CLEAR224" : (oseqCopy ? "COPY224TO0" : "OTHER"),
                                 context.frame.fbp, static_cast<int>(state.prim.type),
                                 state.prim.tme ? 1 : 0, context.tex0.tbp0,
                                 written.x0, written.y0, written.x1, written.y1);
                }
            }
        }
        // TOL_TRACE_GSPRIM_FILTER=1: log every primitive that is NOT one of the two known steady-state
        // patterns, with no timing assumption at all. The two known ones are the tiled opaque black clear
        // (fbp 224, type 4, tme 0) and the page-224 -> page-0 display copy (tme 1, tbp0 7168). Everything
        // else - in particular a textured sprite from any other texture page - is reported with its full
        // state. Wall-clock windows proved useless here because the port's run-to-run speed varies by more
        // than 3x, so a fixed window kept closing before the logo cards were reached.
        if (trace.gsPrimFilter != nullptr)
        {
            static uint32_t sFilterLogged = 0u, sFilterSkippedClear = 0u, sFilterSkippedCopy = 0u;
            const bool isClear = (context.frame.fbp == 224u && state.prim.tme == 0 &&
                                  static_cast<int>(state.prim.type) == 4);
            const bool isCopy = (state.prim.tme != 0 && context.tex0.tbp0 == 7168u && context.frame.fbp == 0u);
            // Scene-phase display copy (page 280 -> page 0) and the black-clear copy are steady state too.
            const bool isCopy280 = (state.prim.tme != 0 && context.tex0.tbp0 == 8960u && context.frame.fbp == 0u);
            const bool isClearCopy = (state.prim.tme == 0 && context.frame.fbp == 0u &&
                                      context.tex0.tbp0 == 7168u);
            const bool isTextured = (state.prim.tme != 0);
            if (isClear)
                ++sFilterSkippedClear;
            else if (isCopy || isCopy280 || isClearCopy)
                ++sFilterSkippedCopy;
            // Only draws that can be the missing artwork: sprites into any framebuffer other than the
            // display page. These are counted/printed with full state, so "drawn but untextured" and
            // "drawn from the wrong texture page" are distinguishable. The tiled clear and the display
            // copy are counted only, so the cap cannot be exhausted before the logo cards are reached.
            else if (state.prim.type == 6 &&
                     !(context.frame.fbp == 112u && state.prim.tme == 0) && sFilterLogged < 2000u)
            {
                ++sFilterLogged;
                const GSTex0Reg &ft0 = context.tex0;
                const GSVertex &fv0 = batch.vertices[0];
                const GSVertex &fv1 = batch.vertices[batch.vertexCount > 1u ? 1u : 0u];
                std::fprintf(stderr,
                             "[gsfilter] #%u verts=%u fbp=%u fbw=%u fpsm=%u | type=%d iip=%d tme=%d abe=%d "
                             "| tex tbp0=%u tbw=%u psm=%u tcc=%d tfx=%d cbp=%u cpsm=%u csa=%u "
                             "| rgba0=%u,%u,%u,%u rgba1=%u,%u,%u,%u | v0=(%.1f,%.1f) v1=(%.1f,%.1f) "
                             "uv0=%u,%u uv1=%u,%u | written=[%u,%u..%u,%u] alpha=0x%llX "
                             "clear=%u copy=%u\n",
                             sFilterLogged, batch.vertexCount,
                             context.frame.fbp, context.frame.fbw, context.frame.psm,
                             static_cast<int>(state.prim.type), state.prim.iip ? 1 : 0,
                             state.prim.tme ? 1 : 0, state.prim.abe ? 1 : 0,
                             ft0.tbp0, ft0.tbw, ft0.psm, ft0.tcc, ft0.tfx, ft0.cbp, ft0.cpsm, ft0.csa,
                             fv0.r, fv0.g, fv0.b, fv0.a, fv1.r, fv1.g, fv1.b, fv1.a,
                             fv0.x, fv0.y, fv1.x, fv1.y, fv0.u, fv0.v, fv1.u, fv1.v,
                             written.x0, written.y0, written.x1, written.y1,
                             static_cast<unsigned long long>(context.alpha),
                             sFilterSkippedClear, sFilterSkippedCopy);
            }
        }
        // TOL_TRACE_GSTOP=<fromSec>[,<toSec>[,<maxLines>]]: wide draws into the scene pages whose
        // footprint reaches the top band, with the full colour/fog/alpha state the band depends on.
        if (const char *const topSpec = trace.gsTop)
        {
            static const auto sTopStart = std::chrono::steady_clock::now();
            static bool sTopParsed = false;
            static double sTopFrom = 0.0, sTopTo = 1.0e9;
            static uint32_t sTopMax = 400u, sTopLines = 0u;
            if (!sTopParsed)
            {
                sTopParsed = true;
                double fromSec = 0.0, toSec = 1.0e9;
                unsigned long maxLines = 400ul;
                const int got = std::sscanf(topSpec, "%lf,%lf,%lu", &fromSec, &toSec, &maxLines);
                if (got >= 1) sTopFrom = fromSec;
                if (got >= 2) sTopTo = toSec;
                if (got >= 3) sTopMax = static_cast<uint32_t>(maxLines);
                std::fprintf(stderr, "[gstop] window %.2f..%.2f s, max %u\n", sTopFrom, sTopTo, sTopMax);
            }
            const double topNow =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - sTopStart).count();
            if (topNow >= sTopFrom && topNow <= sTopTo && sTopLines < sTopMax &&
                (context.frame.fbp == 224u || context.frame.fbp == 280u) &&
                written.y0 < 128u && written.width() >= 100u)
            {
                ++sTopLines;
                const GSTex0Reg &tt0 = context.tex0;
                const GSVertex &tv0 = batch.vertices[0];
                const GSVertex &tv1 = batch.vertices[batch.vertexCount > 1u ? 1u : 0u];
                const GSVertex &tv2 = batch.vertices[batch.vertexCount > 2u ? 2u : 0u];
                std::fprintf(stderr,
                             "[gstop] t=%.2f fr=%u #%u fbp=%u type=%d iip=%d tme=%d abe=%d fge=%d fst=%d | "
                             "tex tbp0=%u tbw=%u psm=%u tcc=%d tfx=%d cbp=%u cpsm=%u csa=%u | "
                             "fogcol=%u,%u,%u | rgba0=%u,%u,%u,%u rgba1=%u,%u,%u,%u rgba2=%u,%u,%u,%u | "
                             "fog=%u,%u,%u | v0=(%.1f,%.1f) v1=(%.1f,%.1f) v2=(%.1f,%.1f) | "
                             "written=[%u,%u..%u,%u] scissor=[%d,%d..%d,%d] alpha=0x%llX\n",
                             topNow, watch::frameNumber(), sTopLines, context.frame.fbp,
                             static_cast<int>(state.prim.type), state.prim.iip ? 1 : 0, state.prim.tme ? 1 : 0,
                             state.prim.abe ? 1 : 0, state.prim.fge ? 1 : 0, state.prim.fst ? 1 : 0,
                             tt0.tbp0, tt0.tbw, tt0.psm, tt0.tcc, tt0.tfx, tt0.cbp, tt0.cpsm, tt0.csa,
                             state.fogR, state.fogG, state.fogB,
                             tv0.r, tv0.g, tv0.b, tv0.a, tv1.r, tv1.g, tv1.b, tv1.a,
                             tv2.r, tv2.g, tv2.b, tv2.a, tv0.fog, tv1.fog, tv2.fog,
                             tv0.x, tv0.y, tv1.x, tv1.y, tv2.x, tv2.y,
                             written.x0, written.y0, written.x1, written.y1,
                             context.scissor.x0, context.scissor.y0, context.scissor.x1, context.scissor.y1,
                             static_cast<unsigned long long>(context.alpha));
            }
        }
        // TOL_TRACE_GSTITLE=1: one draw per (frame, target, texture) with the depth/alpha state.
        if (trace.gsTitle != nullptr)
        {
            static uint32_t sTitleLines = 0u;
            static uint32_t sTitleFrame = 0xFFFFFFFFu;
            struct TitleKey { uint32_t fbp, tbp0, psm, tw, th, test, cbp; };
            static TitleKey sTitleKeys[512] = {};
            static uint32_t sTitleKeyCount = 0u;
            const uint32_t tFrame = watch::frameNumber();
            if (tFrame != sTitleFrame)
            {
                sTitleFrame = tFrame;
                sTitleKeyCount = 0u;
            }
            if (tFrame >= 1950u && tFrame <= 2400u && sTitleLines < 4000u)
            {
                const GSTex0Reg &t0 = context.tex0;
                const TitleKey key{context.frame.fbp, t0.tbp0, t0.psm, t0.tw, t0.th,
                                   static_cast<uint32_t>(context.test), t0.cbp};
                bool seen = false;
                for (uint32_t i = 0u; i < sTitleKeyCount; ++i)
                    if (sTitleKeys[i].fbp == key.fbp && sTitleKeys[i].tbp0 == key.tbp0 &&
                        sTitleKeys[i].psm == key.psm && sTitleKeys[i].tw == key.tw &&
                        sTitleKeys[i].th == key.th && sTitleKeys[i].test == key.test &&
                        sTitleKeys[i].cbp == key.cbp)
                    {
                        seen = true;
                        break;
                    }
                if (!seen && sTitleKeyCount < 512u)
                {
                    sTitleKeys[sTitleKeyCount++] = key;
                    ++sTitleLines;
                    const GSVertex &tv0 = batch.vertices[0];
                    const GSVertex &tv1 = batch.vertices[batch.vertexCount > 1u ? 1u : 0u];
                    const GSVertex &tv2 = batch.vertices[batch.vertexCount > 2u ? 2u : 0u];
                    std::fprintf(stderr,
                                 "[gstitle] fr=%u n=%u fbp=%u type=%d tme=%d abe=%d iip=%d | "
                                 "tbp0=%u tbw=%u psm=%u tw=%u th=%u cbp=%u tcc=%d tfx=%d | "
                                 "alpha=0x%llX test=0x%llX fbmsk=0x%X zbp=%u zpsm=%u zmask=%d | "
                                 "z=(%.0f,%.0f,%.0f) rgba0=%u,%u,%u,%u | wr=[%u,%u..%u,%u] verts=%u\n",
                                 tFrame, sTitleLines, context.frame.fbp, static_cast<int>(state.prim.type),
                                 state.prim.tme ? 1 : 0, state.prim.abe ? 1 : 0, state.prim.iip ? 1 : 0,
                                 t0.tbp0, t0.tbw, t0.psm, t0.tw, t0.th, t0.cbp, t0.tcc, t0.tfx,
                                 static_cast<unsigned long long>(context.alpha),
                                 static_cast<unsigned long long>(context.test), context.frame.fbmsk,
                                 context.zbuf.zbp, static_cast<unsigned>(context.zbuf.psm),
                                 context.zbuf.zmask ? 1 : 0, tv0.z, tv1.z, tv2.z,
                                 tv0.r, tv0.g, tv0.b, tv0.a,
                                 written.x0, written.y0, written.x1, written.y1, batch.vertexCount);
                }
            }
        }
        // TOL_TRACE_GSBAND=<fromSec>[,<maxLines>]: first untextured scene draws of each frame whose
        // footprint reaches the top rows, so the sea/backdrop vertex colours can be read directly.
        if (const char *const bandSpec = trace.gsBand)
        {
            static const auto sBandStart = std::chrono::steady_clock::now();
            static bool sBandParsed = false;
            static double sBandFrom = 0.0;
            static uint32_t sBandMax = 400u, sBandLines = 0u, sBandFrame = 0xFFFFFFFFu;
            static uint32_t sBandPerFrame = 0u;
            if (!sBandParsed)
            {
                sBandParsed = true;
                double fromSec = 0.0;
                unsigned long maxLines = 400ul;
                const int got = std::sscanf(bandSpec, "%lf,%lu", &fromSec, &maxLines);
                if (got >= 1) sBandFrom = fromSec;
                if (got >= 2) sBandMax = static_cast<uint32_t>(maxLines);
                std::fprintf(stderr, "[gsband] from %.2f s, max %u\n", sBandFrom, sBandMax);
            }
            const double bandNow =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - sBandStart).count();
            const uint32_t bandFrame = watch::frameNumber();
            if (bandFrame != sBandFrame)
            {
                sBandFrame = bandFrame;
                sBandPerFrame = 0u;
            }
            if (bandNow >= sBandFrom && sBandLines < sBandMax && sBandPerFrame < 60u &&
                (context.frame.fbp == 224u || context.frame.fbp == 280u) && state.prim.tme != 0 &&
                written.y0 < 100u && written.width() >= 4u)
            {
                ++sBandLines;
                ++sBandPerFrame;
                const GSVertex &bv0 = batch.vertices[0];
                const GSVertex &bv1 = batch.vertices[batch.vertexCount > 1u ? 1u : 0u];
                const GSVertex &bv2 = batch.vertices[batch.vertexCount > 2u ? 2u : 0u];
                const GSTex0Reg &bt0 = context.tex0;
                std::fprintf(stderr,
                             "[gsband] t=%.2f fr=%u #%u fbp=%u type=%d iip=%d abe=%d fge=%d alpha=0x%llX | "
                             "tbp0=%u tbw=%u psm=%u tcc=%d tfx=%d cbp=%u cpsm=%u csm=%u csa=%u | "
                             "rgba0=%u,%u,%u,%u rgba1=%u,%u,%u,%u rgba2=%u,%u,%u,%u | "
                             "v0=(%.1f,%.1f) v1=(%.1f,%.1f) v2=(%.1f,%.1f) | st0=(%.4f,%.4f) st1=(%.4f,%.4f) | "
                             "written=[%u,%u..%u,%u]\n",
                             bandNow, bandFrame, sBandLines, context.frame.fbp,
                             static_cast<int>(state.prim.type), state.prim.iip ? 1 : 0,
                             state.prim.abe ? 1 : 0, state.prim.fge ? 1 : 0,
                             static_cast<unsigned long long>(context.alpha),
                             bt0.tbp0, bt0.tbw, bt0.psm, bt0.tcc, bt0.tfx, bt0.cbp, bt0.cpsm, bt0.csm, bt0.csa,
                             bv0.r, bv0.g, bv0.b, bv0.a, bv1.r, bv1.g, bv1.b, bv1.a,
                             bv2.r, bv2.g, bv2.b, bv2.a,
                             bv0.x, bv0.y, bv1.x, bv1.y, bv2.x, bv2.y,
                             bv0.s, bv0.t, bv1.s, bv1.t,
                             written.x0, written.y0, written.x1, written.y1);
            }
        }
        // Temporary diagnostic: log small storm draws touching a rectangle.
        if (const char *const rectSpec = tol::env::cstr("TOL_TRACE_RECT"))
        {
            static bool sRectParsed = false;
            static int sRectX0 = 0, sRectY0 = 0, sRectX1 = 0, sRectY1 = 0;
            static uint32_t sRectLogged = 0u;
            if (!sRectParsed) {
                sRectParsed = true;
                (void)std::sscanf(rectSpec, "%d,%d,%d,%d", &sRectX0, &sRectY0, &sRectX1, &sRectY1);
            }
            if (sRectLogged < 10000u && context.frame.fbp == 224u &&
                watch::frameNumber() >= 1800u &&
                int(written.x1) > sRectX0 && int(written.x0) < sRectX1 &&
                int(written.y1) > sRectY0 && int(written.y0) < sRectY1)
            {
                ++sRectLogged;
                const GSTex0Reg &rt0 = context.tex0;
                const GSVertex &rv0 = batch.vertices[0];
                const GSVertex &rv1 = batch.vertices[batch.vertexCount > 1u ? 1u : 0u];
                std::fprintf(stderr,
                             "[gsrect] #%u fr=%u fbp=%u type=%d verts=%u iip=%d tme=%d abe=%d "
                             "test=0x%llX alpha=0x%llX | tex tbp0=%u tbw=%u psm=%u tw=%u th=%u tcc=%d tfx=%d cbp=%u cpsm=%u | "
                             "rgba0=%u,%u,%u,%u rgba1=%u,%u,%u,%u | "
                             "v0=(%.1f,%.1f) v1=(%.1f,%.1f) stq0=(%.2f,%.2f,%.2f) stq1=(%.2f,%.2f,%.2f) | "
                             "wr=[%u,%u..%u,%u]\n",
                             sRectLogged, watch::frameNumber(), context.frame.fbp,
                             static_cast<int>(state.prim.type), batch.vertexCount,
                             state.prim.iip ? 1 : 0, state.prim.tme ? 1 : 0, state.prim.abe ? 1 : 0,
                             static_cast<unsigned long long>(context.test),
                             static_cast<unsigned long long>(context.alpha),
                             rt0.tbp0, rt0.tbw, rt0.psm, rt0.tw, rt0.th, rt0.tcc, rt0.tfx,
                             rt0.cbp, rt0.cpsm,
                             rv0.r, rv0.g, rv0.b, rv0.a, rv1.r, rv1.g, rv1.b, rv1.a,
                             rv0.x, rv0.y, rv1.x, rv1.y,
                             rv0.s, rv0.t, rv0.q, rv1.s, rv1.t, rv1.q,
                             written.x0, written.y0, written.x1, written.y1);
            }
        }
        // TOL_TRACE_GSPRIM_WINDOW=<fromSec>[,<toSec>[,<maxLines>]]: log EVERY primitive submitted inside a
        // wall-clock window (seconds since process start), with the full state that decides whether it can put
        // anything on screen. The older TOL_TRACE_GSPRIM only samples every 1000th primitive, and during the
        // logo cards almost every sample lands in the tiled screen clear, so the card's own sprite draw was
        // never observed. This one is unconditional within its window: it answers "is the card submitted as a
        // textured sprite at all, and if so into which page, from which texture, with which alpha".
        if (const char *const windowSpec = trace.gsPrimWindow)
        {
            static const auto sWinStart = std::chrono::steady_clock::now();
            static bool sWinParsed = false;
            static double sWinFrom = 0.0, sWinTo = 1.0e9;
            static uint32_t sWinMax = 400u;
            static uint32_t sWinLines = 0u;
            if (!sWinParsed)
            {
                sWinParsed = true;
                double fromSec = 0.0, toSec = 1.0e9;
                unsigned long maxLines = 400ul;
                const int got = std::sscanf(windowSpec, "%lf,%lf,%lu", &fromSec, &toSec, &maxLines);
                if (got >= 1)
                    sWinFrom = fromSec;
                if (got >= 2)
                    sWinTo = toSec;
                if (got >= 3)
                    sWinMax = static_cast<uint32_t>(maxLines);
                std::fprintf(stderr, "[gswin] window %.2f..%.2f s, max %u primitives\n", sWinFrom, sWinTo, sWinMax);
            }
            const double winNow =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - sWinStart).count();
            if (winNow >= sWinFrom && winNow <= sWinTo && sWinLines < sWinMax)
            {
                ++sWinLines;
                const GSTex0Reg &wt0 = context.tex0;
                const GSVertex &wv0 = batch.vertices[0];
                const GSVertex &wv1 = batch.vertices[batch.vertexCount > 1u ? 1u : 0u];
                std::fprintf(stderr,
                             "[gswin] t=%.3f #%u verts=%u fbp=%u fbw=%u fpsm=%u | type=%d iip=%d tme=%d abe=%d "
                             "| tex tbp0=%u tbw=%u psm=%u tcc=%d tfx=%d cbp=%u cpsm=%u csa=%u "
                             "| rgba0=%u,%u,%u,%u rgba1=%u,%u,%u,%u | v0=(%.1f,%.1f) v1=(%.1f,%.1f) "
                             "uv0=%u,%u uv1=%u,%u | written=[%u,%u..%u,%u] alpha=0x%llX\n",
                             winNow, sWinLines, batch.vertexCount,
                             context.frame.fbp, context.frame.fbw, context.frame.psm,
                             static_cast<int>(state.prim.type), state.prim.iip ? 1 : 0,
                             state.prim.tme ? 1 : 0, state.prim.abe ? 1 : 0,
                             wt0.tbp0, wt0.tbw, wt0.psm, wt0.tcc, wt0.tfx, wt0.cbp, wt0.cpsm, wt0.csa,
                             wv0.r, wv0.g, wv0.b, wv0.a, wv1.r, wv1.g, wv1.b, wv1.a,
                             wv0.x, wv0.y, wv1.x, wv1.y, wv0.u, wv0.v, wv1.u, wv1.v,
                             written.x0, written.y0, written.x1, written.y1,
                             static_cast<unsigned long long>(context.alpha));
            }
        }
        // correct, yet the frame is black - so the question is whether the sprites sample empty texture data or
        // blend themselves away. Prints the prim flags, the ALPHA register's blend factors, the texture setup,
        // two sampled texels from VRAM, the first vertex's colour/coords and the scissor.
        if (trace.gsPrim != nullptr) {
            static uint32_t sPrims = 0u;
            ++sPrims;
            if (sPrims <= 10u || (sPrims % 1000u) == 0u) {
                const GSTex0Reg &t0 = context.tex0;
                const uint64_t alpha = context.alpha;
                const GSVertex &v0 = batch.vertices[0];
                uint32_t texelA = 0u, texelB = 0u;
                bool texRead = false;
                if (vram.attached() && t0.psm <= 3u) {
                    texelA = vram.read(t0.psm, t0.tbp0, t0.tbw, 0u, 0u);
                    texelB = vram.read(t0.psm, t0.tbp0, t0.tbw, 8u, 8u);
                    texRead = true;
                }
                std::fprintf(stderr,
                             "[gsprim] #%u type=%d iip=%d tme=%d abe=%d tcc=%d tfx=%d A=%llu B=%llu C=%llu "
                             "D=%llu FIX=%llu texRead=%d texel=0x%08X/0x%08X\n",
                             sPrims, static_cast<int>(state.prim.type), state.prim.iip ? 1 : 0,
                             state.prim.tme ? 1 : 0, state.prim.abe ? 1 : 0, t0.tcc, t0.tfx,
                             static_cast<unsigned long long>(alpha & 3ull),
                             static_cast<unsigned long long>((alpha >> 2) & 3ull),
                             static_cast<unsigned long long>((alpha >> 4) & 3ull),
                             static_cast<unsigned long long>((alpha >> 6) & 3ull),
                             static_cast<unsigned long long>((alpha >> 32) & 0xFFull), texRead ? 1 : 0, texelA,
                             texelB);
                std::fprintf(stderr,
                             "[gsprim]      tex tbp0=%u tbw=%u psm=%u tw=%u th=%u cbp=%u cpsm=%u csa=%u\n",
                             t0.tbp0, t0.tbw, t0.psm, t0.tw, t0.th, t0.cbp, t0.cpsm, t0.csa);
                std::fprintf(stderr,
                             "[gsprim]      v0=(%.1f,%.1f) rgba=%u,%u,%u,%u uv=%u,%u q=%.2f scissor=[%d,%d..%d,%d] "
                             "frameFbp=%u psm=%u ofx=%u ofy=%u adj=(%.1f,%.1f)\n",
                             v0.x, v0.y, v0.r, v0.g, v0.b, v0.a, v0.u, v0.v, v0.q, context.scissor.x0,
                             context.scissor.y0, context.scissor.x1, context.scissor.y1, context.frame.fbp,
                             context.frame.psm, context.xyoffset.ofx, context.xyoffset.ofy,
                             v0.x - context.xyoffset.ofx / 16.0f, v0.y - context.xyoffset.ofy / 16.0f);
            }
        }
        // identity, its state, and the region they write. This is the draw side of "nothing renders": the
        // presenter has already been eliminated (forcing the draw target still yields black frames).
        if (trace.gsFrame != nullptr) {
            static uint32_t sDraws = 0u;
            ++sDraws;
            if (sDraws <= 8u || (sDraws % 500u) == 0u)
                std::fprintf(stderr,
                             "[gsdraw] #%u surf base=%u psm=%u fbw=%u %ux%u scale=%u undefined=%d "
                             "needsUpload=%d patches=%zu dirty=%d written=[%u,%u..%u,%u]\n",
                             sDraws, color->base, color->psm, color->bufferWidth, color->width, color->height,
                             color->scale, color->undefined ? 1 : 0, color->needsUpload.empty() ? 0 : 1,
                             color->cpuPatches.size(), color->gpuDirty.empty() ? 0 : 1, written.x0, written.y0,
                             written.x1, written.y1);
        }

        // Distinct FRAME views can name the same GS pages. When the switch can
        // be satisfied by GPU page copies alone, keep the batch queue open and
        // let the flush import the old view just before this view's first draw;
        // anything needing local memory still lands the queue first.
        if (streamPrepareSurface != nullptr && streamPrepareSurface != color) {
            // The previous deferred view never queued a batch, so it needs none.
            streamPrepareSurface = nullptr;
        }
        const uint64_t epoch = targets->mutationEpoch();
        if (targets->lazyPageSyncCapable(*color)) {
            // Shared page ownership: each batch pulls only the pages it
            // touches inside the flush, in draw order.
            preparedColor = color;
            preparedColorEpoch = epoch;
        } else if (preparedColor != color || preparedColorEpoch != epoch) {
            ProfTimer ptPrepare(*this, profNanos, kProfPrepare);
            StageGuard prepareStage(profStage, 1);
            const bool pendingAlias = pendingDrawsTouchOthers(color->pages, color);
            const bool canDefer = pendingAlias && targets->canDeferColorPrepare(*color);
            if (pendingAlias && canDefer) {
                // The view switch only needs GPU page copies; record them at
                // this point in the draw stream instead of landing the queue.
                streamPrepareSurface = color;
                preparedColor = color;
                preparedColorEpoch = targets->mutationEpoch();
            } else {
                if (pendingAlias) {
                    if (!flushDraws())
                        return;
                }
                {
                    if (!targets->prepareColorView(*color, error)) {
                        setError(std::move(error));
                        return;
                    }
                }
                preparedColor = color;
                preparedColorEpoch = targets->mutationEpoch();
            }
        }

        GsTestState test = gsDecodeTest(context.test);
        // Alpha test NEVER makes every fragment fail. The GS still performs
        // the AFAIL action: KEEP is a no-op, FB_ONLY/RGB_ONLY write colour
        // (without depth), and ZB_ONLY writes depth only. The shader can only
        // discard, so handle the always-failing cases with the pipeline state.
        bool alphaFailColorOnly = false;
        bool alphaFailDepthOnly = false;
        bool alphaFailRgbOnly = false;
        if (test.alphaTestEnabled && test.alphaTest == kAlphaNever &&
            state.prim.type != GS_PRIM_LINE) {
            switch (test.alphaFail) {
            case kAfailKeep:
                return;
            case kAfailFbOnly:
                alphaFailColorOnly = true;
                break;
            case kAfailZbOnly:
                alphaFailDepthOnly = true;
                break;
            case kAfailRgbOnly:
                alphaFailColorOnly = true;
                alphaFailRgbOnly = context.frame.psm == GS_PSM_CT32;
                break;
            default:
                return;
            }
            test.alphaTestEnabled = false;
        }
        // RGB24 has no destination alpha, so DATE always passes there.
        const bool destinationAlphaTest = test.destinationAlphaTestEnabled &&
            (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT16 ||
             context.frame.psm == GS_PSM_CT16S);
        // Inactive depth must not grow/discard a live surface during colour-only passes.
        const bool wantsDepth = gsIsDepthPsm(context.zbuf.psm) && test.depthTestEnabled &&
            (!context.zbuf.zmask || test.depthTest != kDepthAlways);
        GsSurface *depth = nullptr;
        if (wantsDepth) {
            depth = targets->acquire(context.zbuf.zbp << 5u, context.frame.fbw,
                                     context.zbuf.psm, true, neededWidth,
                                     neededHeight, error);
            if (!depth) {
                setError(std::move(error));
                return;
            }
        }

        DrawBatch draw{};
        draw.color = color;
        draw.depth = depth;
        draw.prepareColor = streamPrepareSurface == color;
        draw.written = written;
        draw.dateTest = destinationAlphaTest && !device.framebufferFetch();
        draw.overwritten = opaqueSpriteBounds(batch, *color, test);
        gsMarkPages(draw.writtenPages, color->base, color->bufferWidth, color->psm,
                    written.width(), written.height(), written.x0, written.y0);
        // GS colour and depth share VRAM. A colour draw whose pages overlap a
        // depth surface overwrites those Z bytes on hardware; the GPU's depth
        // texture is a separate allocation, so make the queued depth writes
        // final first and retire the stale depth view to match local memory.
        if (targets->touchesDepth(draw.writtenPages)) {
            if (!flushDraws())
                return;
            targets->invalidateDepthAliases(draw.writtenPages);
        }

        GsAlphaState alpha = gsDecodeAlpha(context.alpha);
        // A constant factor leaves the shader free to store the original alpha.
        if (vertexFixedAlpha >= 0) {
            alpha.c = kBlendAlphaFixed;
            alpha.fix = static_cast<uint8_t>(vertexFixedAlpha);
        }
        const GsBlendTranslation blend = gsTranslateBlend(alpha, state.prim.abe);
        const bool framebufferFetch = device.framebufferFetch();
        if (!framebufferFetch && blend.enabled && !blend.exact)
            ++stats.inexactBlends;
        if (!framebufferFetch && state.colclamp == 0u)
            ++stats.disabledColorClamps;
        if (!framebufferFetch && test.destinationAlphaTestEnabled)
            ++stats.destinationAlphaTests;
        if (test.alphaTestEnabled && test.alphaFail != kAfailKeep)
            ++stats.alphaFailModes;

        bool partialMask = false;
        uint8_t writeMask = colorWriteMaskFromFbmsk(context.frame.fbmsk, partialMask);
        if (alphaFailDepthOnly)
            writeMask = 0u;
        else if (alphaFailRgbOnly)
            writeMask &= static_cast<uint8_t>(~SDL_GPU_COLORCOMPONENT_A);
        if (!framebufferFetch && partialMask)
            ++stats.partialChannelMasks;

        // The GS blend factor is A/128 while the host reads the emitted alpha
        // as A/255, so the shader scales it. That makes the stored alpha wrong,
        // which only matters if the alpha channel is written at all -- so it is
        // dropped from the write mask instead. Framebuffer fetch avoids this
        // fallback limitation, including later effects which sample alpha.
        if (!framebufferFetch && blend.enabled && alpha.c == kBlendAlphaDest)
            ++stats.destinationAlphaFactors;
        const bool scaleAlpha = !framebufferFetch && blend.enabled && alpha.c == kBlendAlphaSource;
        // Those draws still write their alpha on the GS, and games read it
        // back: TOL draws its characters into a layer whose alpha becomes the
        // shadow mask. A second pass over the same primitives stores it.
        const bool alphaPass = scaleAlpha && (writeMask & SDL_GPU_COLORCOMPONENT_A) != 0u;
        if (scaleAlpha) {
            writeMask &= static_cast<uint8_t>(~SDL_GPU_COLORCOMPONENT_A);
            // Alpha above 0x80 asks for a blend factor greater than one, which
            // a fixed-point attachment cannot carry.
            for (uint8_t index = 0u; index < batch.vertexCount; ++index) {
                if (batch.vertices[index].a > 0x80u) {
                    ++stats.saturatedBlendFactors;
                    break;
                }
            }
        }

        draw.pipeline.colorFormat = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        draw.pipeline.depthFormat = device.depthFormat();
        draw.pipeline.hasDepth = depth != nullptr ? 1u : 0u;
        draw.pipeline.depthCompare =
            static_cast<uint8_t>(gsTranslateDepthCompare(test.depthTest, test.depthTestEnabled));
        draw.pipeline.depthWrite = (depth != nullptr && !context.zbuf.zmask && !alphaFailColorOnly) ? 1u : 0u;
        draw.pipeline.colorWriteMask = writeMask;
        draw.pipeline.blendEnabled = !framebufferFetch && blend.enabled ? 1u : 0u;
        draw.pipeline.sourceFactor = static_cast<uint8_t>(blend.sourceFactor);
        draw.pipeline.destinationFactor = static_cast<uint8_t>(blend.destinationFactor);
        draw.pipeline.blendOperation = static_cast<uint8_t>(blend.operation);
        draw.usesBlendConstant = !framebufferFetch && blend.usesConstant;
        draw.blendConstant = framebufferFetch ? 0.0f : blend.constant;
        draw.fragmentUniforms.blend[0] = uint32_t(context.alpha & 0xffu) |
            (uint32_t((context.alpha >> 32u) & 0xffu) << 8u);
        draw.fragmentUniforms.blend[1] = context.frame.fbmsk;
        draw.fragmentUniforms.blend[2] = uint32_t(context.test);
        draw.fragmentUniforms.blend[3] = (state.prim.abe ? 1u : 0u) |
            (state.colclamp ? 2u : 0u) | (state.pabe ? 4u : 0u) |
            ((context.fba & 1u) ? 8u : 0u) | (uint32_t(context.frame.psm) << 8u);

        draw.vertexUniforms.targetSize[0] = static_cast<float>(color->width);
        draw.vertexUniforms.targetSize[1] = static_cast<float>(color->height);
        draw.vertexUniforms.targetSize[2] = 1.0f / static_cast<float>(color->width);
        draw.vertexUniforms.targetSize[3] = 1.0f / static_cast<float>(color->height);
        // In GS pixels, before the viewport scales them: half a host pixel,
        // so GS pixel p covers exactly host pixels [p*scale, (p+1)*scale) and
        // its sample point lands on the first of them. Half a GS pixel would
        // be right only at 1x; above it every primitive, and every copy TOL
        // makes of the frame, sat half a native pixel off.
        const float sampleOffset = kSampleOffset / static_cast<float>(std::max(color->scale, 1u));
        draw.vertexUniforms.adjust[0] = sampleOffset;
        draw.vertexUniforms.adjust[1] = sampleOffset;
        draw.vertexUniforms.adjust[2] = kClipYDirection;

        uint32_t control = 0u;
        if (state.prim.fge)
            control |= kFragFlagFge;
        if (test.alphaTestEnabled)
            control |= kFragFlagAte;
        if (destinationAlphaTest) {
            control |= kFragFlagDate;
            if (test.destinationAlphaMode)
                control |= kFragFlagDateMode;
        }

        float textureWidth = 1.0f;
        float textureHeight = 1.0f;
        CommandBuffer feedbackCommands;
        GsClampState clampState{};
        draw.texture = dummyTexture;
        float textureScale = 1.0f;
        if (state.prim.tme) {
            ++stats.texturedPrimitives;

            // A texture read of a region a render target already holds can
            // bind that target instead of resolving it to local memory and
            // rebuilding a native-resolution copy. It is the common case for
            // render-to-texture, and at a render scale above 1 it is also the
            // more accurate one: the copy would be downsampled.
            //
            // Not when it is the target being drawn into -- reading and
            // writing one attachment in a single draw is undefined.
            {
            ProfTimer ptTex(*this, profNanos, kProfTex);
            StageGuard texStage(profStage, 2);
            SDL_GPUTexture *texture = nullptr;
            DirectIndexedTexture directIndexed{};
            GsSurface *sampled = nullptr;
            FeedbackPadding feedbackPadding;
            const GsPageSet sourcePages = textures->sourcePagesFor(state);
            // A live target that owes nothing to local memory needs no flush:
            // draws queued into it stay ahead of this one within the flush. The
            // target being drawn into is read through a snapshot taken there.
            GsSurface *candidate = gsIsIndexedPsm(context.tex0.psm) ? nullptr
                : targets->sampleCandidate(context.tex0.tbp0, context.tex0.psm, context.tex0.tbw);
            // A deferred colour-view import copies every aliased page from
            // earlier queued targets into this one before its batch runs, so
            // sampling a texture stored in this target is already ordered once
            // that import is pending. The raw pending-set test would reject it
            // and force a flush per view switch.
            const bool deferredSync = streamPrepareSurface == color && candidate == color &&
                                      (sourcePages & ~color->pages).none();
            const bool lazyCandidate = candidate && candidate != color &&
                                       targets->lazyPageSyncCapable(*candidate);
            const bool inOrder = candidate &&
                                 (lazyCandidate ||
                                  (candidate->cpuPatches.empty() && candidate->needsUpload.empty() &&
                                   (deferredSync || !pendingDrawsTouchOthers(sourcePages, candidate))));
            const bool readsItself = inOrder && candidate == color &&
                canSnapshotFeedback(batch, *color, feedbackPadding) &&
                feedbackPadding.uploads[0].empty() && feedbackPadding.uploads[1].empty();
            static const bool sNoLiveSample = tol::env::present("TOL_NO_LIVE_SAMPLE");
            if (!sNoLiveSample && (inOrder || lazyCandidate) && candidate != color &&
                samplesFitSurface(batch, *candidate)) {
                sampled = candidate;
            } else if (!sNoLiveSample && !readsItself && !gsIsIndexedPsm(context.tex0.psm)) {
                bool grew = false;
                if (candidate && candidate != color && !samplesFitSurface(batch, *candidate) &&
                    (state.textureWidth > candidate->width ||
                     state.textureHeight > candidate->height)) {
                    grew = growSampleSurface(candidate, state, context, error);
                }
                if (grew && targets->lazyPageSyncCapable(*candidate) &&
                    samplesFitSurface(batch, *candidate)) {
                    sampled = candidate;
                } else {
                    if (pendingDrawsTouchTexture(state))
                    {
                        if (!flushDraws())
                            return;
                    }
                    sampled = targets->findSampleSource(context.tex0.tbp0, context.tex0.psm,
                                                        context.tex0.tbw);
                }
            }
            const bool directSample = sampled && sampled != color && samplesFitSurface(batch, *sampled);
            const bool copyFeedback = sampled && !directSample &&
                canSnapshotFeedback(batch, *sampled, feedbackPadding);
            if (context.tex0.tbp0 == 10752u && context.tex0.psm == 0u &&
                state.textureWidth >= 512u) {
                static const bool sTrace = tol::env::present("TOL_TRACE_10752");
                if (sTrace) {
                    static uint32_t sLogs = 0u;
                    if (sLogs < 20u) {
                        ++sLogs;
                        const GSVertex &a = batch.vertices[0];
                        const GSVertex &b = batch.vertices[batch.vertexCount > 1u ? 1u : 0u];
                        std::fprintf(stderr,
                                     "[t10752] #%u fr=%u tw=%u th=%u tbw=%u type=%d verts=%u "
                                     "uv0=%.1f,%.1f uv1=%.1f,%.1f st0=%.4f,%.4f,%.4f "
                                     "st1=%.4f,%.4f,%.4f xy0=%.1f,%.1f xy1=%.1f,%.1f "
                                     "fst=%d linear=%d sc=%d,%d..%d,%d | cand=%p %ux%u fbw=%u pages=%zu "
                                     "inOrder=%d lazy=%d fit=%d sampled=%p fitS=%d direct=%d copyFb=%d "
                                     "color=%p %ux%u\n",
                                     sLogs, watch::frameNumber(), state.textureWidth,
                                     state.textureHeight, context.tex0.tbw,
                                     static_cast<int>(state.prim.type), batch.vertexCount,
                                     a.u / 16.0f, a.v / 16.0f, b.u / 16.0f, b.v / 16.0f,
                                     a.s, a.t, a.q, b.s, b.t, b.q,
                                     a.x, a.y, b.x, b.y, state.prim.fst ? 1 : 0,
                                     state.linearFilter ? 1 : 0, context.scissor.x0,
                                     context.scissor.y0, context.scissor.x1, context.scissor.y1,
                                     (void *)candidate,
                                     candidate ? candidate->width : 0u,
                                     candidate ? candidate->height : 0u,
                                     candidate ? candidate->bufferWidth : 0u,
                                     candidate ? candidate->pages.count() : 0u,
                                     inOrder ? 1 : 0, lazyCandidate ? 1 : 0,
                                     candidate ? (samplesFitSurface(batch, *candidate) ? 1 : 0) : -1,
                                     (void *)sampled,
                                     sampled ? (samplesFitSurface(batch, *sampled) ? 1 : 0) : -1,
                                     directSample ? 1 : 0, copyFeedback ? 1 : 0,
                                     (void *)color, color ? color->width : 0u,
                                     color ? color->height : 0u);
                    }
                }
            }
            // TOL_TRACE_GSFRAME: the display-copy strips sample page 224 (tbp0 7168) into page 0. Record whether
            // that sample resolves to the LIVE render target (which holds the panel) or to VRAM (which reads zero,
            // measured: texel(0,0)=0x00000000) - that decides whether the copy can ever carry the picture.
            if (context.tex0.tbp0 == 7168u && trace.gsFrame != nullptr) {
                static uint32_t sCopyPathLogs = 0u;
                if ((sCopyPathLogs++ % 120u) == 0u) {
                    std::fprintf(stderr,
                                 "[gscopy] target=%u sampled=%s cand=%s%s%s%s inOrder=%d direct=%d feedback=%d "
                                 "candScale=%u candUndef=%d candPending=%d\n",
                                 context.frame.fbp, sampled ? "yes" : "no", candidate ? "yes" : "no",
                                 candidate == color ? "=target" : "", 
                                 (candidate && candidate->undefined) ? " undefined" : "",
                                 (candidate && !candidate->needsUpload.empty()) ? " pending" : "",
                                 inOrder ? 1 : 0, directSample ? 1 : 0, copyFeedback ? 1 : 0,
                                 candidate ? candidate->scale : 0u, (candidate && candidate->undefined) ? 1 : 0,
                                 (candidate && !candidate->needsUpload.empty()) ? 1 : 0);
                }
            }
            // Live targets have not passed through texture-cache TEXA expansion.
            const auto liveTargetTexa = [&] {
                if (context.tex0.psm == GS_PSM_CT24 || context.tex0.psm == GS_PSM_CT16 ||
                    context.tex0.psm == GS_PSM_CT16S) {
                    draw.fragmentUniforms.misc[2] = context.tex0.psm == GS_PSM_CT24 ? 1.0f : 2.0f;
                    draw.fragmentUniforms.misc[3] = static_cast<float>(
                        uint32_t(state.texa.ta0) | (uint32_t(state.texa.ta1) << 8u) |
                        (state.texa.aem ? 0x10000u : 0u));
                }
            };
            if (readsItself) {
                ++dbgFeedback;
                ++stats.textureFeedbackHazards;
                texture = feedbackTextureFor(color->width * color->scale, color->height * color->scale, error);
                if (!texture) {
                    setError(std::move(error));
                    return;
                }
                // The strips of one blur or channel-shuffle pass mostly read
                // pixels no earlier strip of the pass has drawn, so they can
                // share one snapshot, and then one draw call.
                draw.feedback = true;
                draw.snapshot = batches.empty() || !batches.back().feedback || batches.back().color != color ||
                                sampledTexels(batch, *color).intersects(feedbackWritten);
                textureScale = static_cast<float>(color->scale);
                liveTargetTexa();
            } else if (directSample) {
                ++dbgLiveSample;
                texture = sampled->texture;
                draw.source = sampled;
                if (targets->lazyPageSyncCapable(*sampled)) {
                    GsRegion coverage;
                    if (samplesFitSurface(batch, *sampled, &coverage) && !coverage.empty()) {
                        gsMarkPages(draw.samplePages, sampled->base, sampled->bufferWidth,
                                    sampled->psm, coverage.width(), coverage.height(),
                                    coverage.x0, coverage.y0);
                    } else {
                        draw.samplePages = sampled->pages;
                    }
                }
                textureScale = static_cast<float>(sampled->scale);
                ++stats.texturesFromLiveTargets;
                liveTargetTexa();
            } else if (copyFeedback) {
                ++dbgFeedback;
                if (sampled == color)
                    ++stats.textureFeedbackHazards;
                else
                    ++stats.texturesFromLiveTargets;
                {
                    StageGuard snapStage(profStage, 5);
                    texture = snapshotFeedback(*sampled, error, feedbackPadding, feedbackCommands);
                }
                if (!texture) {
                    if (!error.empty())
                        setError(std::move(error));
                    return;
                }
                textureScale = static_cast<float>(sampled->scale);
                liveTargetTexa();
            } else {
                if (sampled == color && sampled != nullptr)
                    ++stats.textureFeedbackHazards;

                std::string textureError;
                DeferredIndex8Info deferredInfo;
                if (gsIsIndexedPsm(context.tex0.psm)) {
                    ProfTimer ptDef(*this, profNanos, kProfTexDefer);
                    DeferredIndex8Status deferredStatus;
                    {
                        deferredStatus = textures->tryDeferredIndex8(
                            state, pendingPages, false, deferredInfo, textureError);
                    }
                    if (deferredStatus == DeferredIndex8Status::PaletteFlush) {
                        const bool paletteInUse =
                            deferredInfo.palette != nullptr &&
                            std::find(openDeferredPalettes.begin(), openDeferredPalettes.end(),
                                      deferredInfo.palette) != openDeferredPalettes.end();
                        if (paletteInUse && !batches.empty())
                        {
                            StageGuard paletteStage(profStage, 4);
                            if (!flushDraws())
                                return;
                        }
                        {
                            deferredStatus = textures->tryDeferredIndex8(
                                state, pendingPages, true, deferredInfo, textureError);
                        }
                    }
                    if (deferredStatus == DeferredIndex8Status::Ready) {
                        // Deferred expand-indexed8: an indexed draw from a
                        // target page expands its texture in the open command
                        // buffer right before its batch. Sampling the target
                        // directly (the former indexed-from-target shortcut)
                        // produced block/vertical-bar corruption and is gone.
                        ++dbgDeferredExpand;
                        texture = deferredInfo.texture;
                        draw.deferredExpand = true;
                        draw.expandSource = deferredInfo.source;
                        draw.deferredPalette = deferredInfo.palette;
                        draw.deferredPages = deferredInfo.pages;
                        draw.deferredWidth = deferredInfo.width;
                        draw.deferredHeight = deferredInfo.height;
                        draw.deferredKey = deferredInfo.key;
                        gsMarkPages(draw.expandPages, deferredInfo.key.tbp0,
                                    deferredInfo.key.tbw, deferredInfo.key.psm,
                                    deferredInfo.width, deferredInfo.height);
                    } else if (!textureError.empty()) {
                        setError(std::move(textureError));
                        return;
                    } else {
                        ++dbgIndexedOther;
                    }
                }

                if (!draw.deferredExpand && !draw.indexedTarget) {
                    // Two reasons a queued batch has to land before a texture is
                    // built. Building one reads local memory, so anything still
                    // queued that draws into the region it reads owes it content.
                    // And a full cache clears itself on the next miss, which would
                    // leave every queued batch holding a released texture.
                    if (!batches.empty() &&
                        (textures->evictionImminent() ||
                         pendingDrawsTouchTexture(state))) {
                        StageGuard preAcquireStage(profStage, 3);
                        if (!flushDraws())
                            return;
                    }

                    {
                        ProfTimer ptAcq(*this, profNanos, kProfTexAcquire);
                        ++dbgTexAcquire;
                        texture = textures->acquire(state, textureError, &directIndexed);
                    }
                    if (!texture && !textureError.empty())
                        setError(std::move(textureError));
                }
            }
            if (texture) {
                if (directIndexed.indices && directIndexed.palette) {
                    texture = directIndexed.indices;
                    draw.paletteTexture = directIndexed.palette;
                    control |= kFragFlagIndexed;
                }
                if (draw.indexedTarget)
                    control |= kFragFlagIndexed | kFragFlagIndexedTarget;
                control |= kFragFlagTme;
                if (state.prim.fst)
                    control |= kFragFlagFst;
                if (context.tex0.tcc != 0u)
                    control |= kFragFlagTcc;
                if (state.linearFilter)
                    control |= kFragFlagLinear;
                // A sprite's UVs can span a texel more than its pixels (TOL's
                // font: 23 texels over 22 pixels), so the GS never reaches the
                // last one. Sampling between native pixels would, and pull in
                // the neighbouring glyph as thin lines and dots.
                // Draws into a CT16 view are channel shuffles: bit-exact
                // copies of reinterpreted pixels. Filtering between native
                // pixels would blend neighbouring halfwords, so they sample
                // on the native grid too, bilinear or not.
                if (state.prim.fst && color->scale > 1u &&
                    (!state.linearFilter || color->psm == GS_PSM_CT16 || color->psm == GS_PSM_CT16S))
                    control |= kFragFlagNativeGrid |
                               (std::min<uint32_t>(color->scale, 15u) << kFragTargetScaleShift);
                textureWidth = static_cast<float>(std::max<uint16_t>(state.textureWidth, 1u));
                textureHeight = static_cast<float>(std::max<uint16_t>(state.textureHeight, 1u));
                clampState = gsDecodeClamp(context.clamp);
                draw.texture = texture;
                draw.texturePages = sourcePages;
            } else {
                // A texture that cannot be built leaves the primitive drawing
                // with vertex colour alone rather than dropping it, so the
                // geometry stays visible and the count says how often.
                ++stats.untranslatedTextures;
            }
            }
        }

        draw.fragmentUniforms.control[0] = control;
        if (draw.indexedTarget) {
            for (uint32_t i = 0u; i < 4u; ++i)
                draw.fragmentUniforms.indexed[i] = draw.indexedPages[i];
        }
        ProfTimer ptTail(*this, profNanos, kProfTail);
        draw.fragmentUniforms.control[1] = static_cast<uint32_t>(test.alphaTest);
        draw.fragmentUniforms.control[2] = context.tex0.tfx;
        draw.fragmentUniforms.control[3] = static_cast<uint32_t>(clampState.wrapU) |
                                           (static_cast<uint32_t>(clampState.wrapV) << 2u);
        draw.fragmentUniforms.fog[0] = static_cast<float>(state.fogR) / 255.0f;
        draw.fragmentUniforms.fog[1] = static_cast<float>(state.fogG) / 255.0f;
        draw.fragmentUniforms.fog[2] = static_cast<float>(state.fogB) / 255.0f;
        draw.fragmentUniforms.fog[3] = static_cast<float>(test.alphaReference) / 255.0f;
        draw.fragmentUniforms.textureSize[0] = textureWidth;
        draw.fragmentUniforms.textureSize[1] = textureHeight;
        draw.fragmentUniforms.textureSize[2] = 1.0f / textureWidth;
        draw.fragmentUniforms.textureSize[3] = 1.0f / textureHeight;
        draw.fragmentUniforms.region[0] = static_cast<float>(clampState.minU);
        draw.fragmentUniforms.region[1] = static_cast<float>(clampState.maxU);
        draw.fragmentUniforms.region[2] = static_cast<float>(clampState.minV);
        draw.fragmentUniforms.region[3] = static_cast<float>(clampState.maxV);
        draw.fragmentUniforms.misc[0] = scaleAlpha ? (255.0f / 128.0f) : 1.0f;
        draw.fragmentUniforms.misc[1] = textureScale;

        const uint32_t scissorScale = color->scale;
        draw.scissor.x = static_cast<int>(context.scissor.x0 * scissorScale);
        draw.scissor.y = static_cast<int>(context.scissor.y0 * scissorScale);
        draw.scissor.w = static_cast<int>((context.scissor.x1 - context.scissor.x0 + 1u) * scissorScale);
        draw.scissor.h = static_cast<int>((context.scissor.y1 - context.scissor.y0 + 1u) * scissorScale);

        const float offsetX = static_cast<float>(context.xyoffset.ofx) / 16.0f;
        const float offsetY = static_cast<float>(context.xyoffset.ofy) / 16.0f;
        const float depthScale =
            1.0f / static_cast<float>(depthMaximumForPsm(context.zbuf.psm));

        const uint32_t firstVertex = static_cast<uint32_t>(vertices.size());
        {
            appendPrimitive(batch, offsetX, offsetY, depthScale);
        }
        const uint32_t addedVertices = static_cast<uint32_t>(vertices.size()) - firstVertex;
        if (addedVertices == 0u)
            return;

        ++stats.primitivesDrawn;
        stats.trianglesDrawn += addedVertices / 3u;

        // The alpha half of a source-alpha blend: the same primitives with
        // blending off, writing exact alpha only, where the colour pass wrote.
        // Colour blending here never reads destination alpha, so drawing all
        // the colour and then all the alpha matches the GS's per-primitive
        // order; with depth write off and the test widened to equality, each
        // pixel takes the alpha of the primitive that won it.
        DrawBatch alphaDraw;
        if (alphaPass) {
            alphaDraw = draw;
            alphaDraw.pipeline.blendEnabled = 0u;
            alphaDraw.pipeline.colorWriteMask = SDL_GPU_COLORCOMPONENT_A;
            alphaDraw.pipeline.depthWrite = 0u;
            if (alphaDraw.pipeline.depthCompare == SDL_GPU_COMPAREOP_GREATER) {
                alphaDraw.pipeline.depthCompare = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
                ++stats.widenedAlphaReplays;
            } else if (alphaDraw.pipeline.depthCompare == SDL_GPU_COMPAREOP_LESS) {
                alphaDraw.pipeline.depthCompare = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
                ++stats.widenedAlphaReplays;
            }
            alphaDraw.usesBlendConstant = false;
            alphaDraw.blendConstant = 0.0f;
            alphaDraw.fragmentUniforms.misc[0] = 1.0f;
            alphaDraw.overwritten = {};
            alphaDraw.snapshot = false;
            alphaDraw.prepareColor = false;
        }

        // Merge into the open batch when nothing about the state changed. The
        // frontend hands over one primitive at a time, so without this every
        // triangle would be its own draw call. A colour/alpha pair grows as a
        // pair.
        const GsRegion exactDrawn = drawnPixels(batch, *color);
        index8::Hazard deferredHazard;
        if (draw.deferredExpand && !alphaPass) {
            if ((draw.writtenPages & draw.expandPages).none())
                deferredHazard.valid = true;
            else
                deferredHazard = computeT8Hazard(batch, draw);
        }
        draw.t8Hazard = deferredHazard.write;
        draw.t8HazardValid = draw.deferredExpand && !alphaPass && deferredHazard.valid;
        const size_t open = batches.size();
        if (alphaPass && !draw.prepareColor && !draw.dateTest && open >= 2u &&
            batches[open - 2u].sameStateAs(draw) &&
            batches[open - 1u].sameStateAs(alphaDraw)) {
            for (size_t index = open - 2u; index < open; ++index) {
                batches[index].vertexCount += addedVertices;
                batches[index].written.merge(draw.written);
                batches[index].writtenPages |= draw.writtenPages;
                batches[index].samplePages |= draw.samplePages;
                batches[index].expandPages |= draw.expandPages;
            }
            notePending(state, draw.deferredExpand ? GsRegion{} : exactDrawn, draw.color,
                        draw.writtenPages, draw.deferredExpand);
        } else if (!alphaPass && !draw.prepareColor && open >= 1u &&
                   batches.back().sameStateAs(draw) &&
                   dateMergeSafe(batches.back(), draw) &&
                   (!draw.deferredExpand ||
                    (batches.back().t8HazardValid && deferredHazard.valid &&
                     !index8::intersects(batches.back().t8Hazard, deferredHazard.sample)))) {
            batches.back().vertexCount += addedVertices;
            batches.back().written.merge(draw.written);
            batches.back().writtenPages |= draw.writtenPages;
            batches.back().samplePages |= draw.samplePages;
            batches.back().expandPages |= draw.expandPages;
            markDateMask(draw);
            if (draw.deferredExpand) {
                for (size_t w = 0u; w < 8u; ++w)
                    batches.back().t8Hazard[w] |= deferredHazard.write[w];
            }
            notePending(state, draw.deferredExpand ? GsRegion{} : exactDrawn, draw.color,
                        draw.writtenPages, draw.deferredExpand);
        } else {
            ++dbgPush;
            notePending(state, draw.deferredExpand ? GsRegion{} : exactDrawn, draw.color,
                        draw.writtenPages, draw.deferredExpand);
            draw.firstVertex = firstVertex;
            draw.vertexCount = addedVertices;
            batches.push_back(draw);
            if (draw.prepareColor) {
                streamPrepareSurface = nullptr;
                ++pendingPrepareMarkers;
            }
            if (draw.deferredExpand && draw.deferredPalette != nullptr &&
                std::find(openDeferredPalettes.begin(), openDeferredPalettes.end(),
                          draw.deferredPalette) == openDeferredPalettes.end())
                openDeferredPalettes.push_back(draw.deferredPalette);
            ++stats.batches;
            if (alphaPass) {
                alphaDraw.firstVertex = firstVertex;
                alphaDraw.vertexCount = addedVertices;
                alphaDraw.t8HazardValid = false;
                batches.push_back(alphaDraw);
                ++stats.batches;
            }
            resetDateMask(batches.back());
        }
        if (draw.snapshot)
            feedbackWritten.clear();
        if (draw.feedback)
            feedbackWritten.merge(drawnPixels(batch, *color));
        // Copy and consume the snapshot before another submission can change its source.
        if (feedbackCommands)
        {
            flushDraws(std::move(feedbackCommands));
            submitCache.valid = false;
        }
        else
        {
            SubmitStateCache &cache = submitCache;
            cache.valid = true;
            cache.state = state;
            cache.epoch = targets->mutationEpoch();
            cache.color = color;
            cache.depth = depth;
            cache.test = test;
            cache.draw = draw;
            cache.alpha = alphaDraw;
            cache.alphaPass = alphaPass;
            cache.vertexAlphaFixed = vertexFixedAlpha >= 0;
            cache.vertexAlphaFix =
                vertexFixedAlpha >= 0 ? static_cast<uint8_t>(vertexFixedAlpha) : 0u;
            cache.guardPages.reset();
            if (state.prim.tme && textures)
                cache.guardPages = textures->sourcePagesFor(state);
            cache.deferredSourcePages.reset();
            if (draw.deferredExpand)
                gsMarkPages(cache.deferredSourcePages, draw.deferredKey.tbp0,
                            draw.deferredKey.tbw, draw.deferredKey.psm, draw.deferredWidth,
                            draw.deferredHeight);
            else if (draw.indexedTarget)
                gsMarkPages(cache.deferredSourcePages, draw.deferredKey.tbp0,
                            draw.deferredKey.tbw, draw.deferredKey.psm, draw.deferredWidth,
                            draw.deferredHeight);
            cache.clutPages.reset();
            if (textures && state.prim.tme)
                cache.clutPages = textures->clutPagesFor(state);
            cache.offsetX = offsetX;
            cache.offsetY = offsetY;
            cache.depthScale = depthScale;
        }
    }

    bool growSampleSurface(GsSurface *&surface, const GSDrawState &state,
                           const GSContext &context, std::string &error) {
        if (surface == nullptr || surface->depth || surface->psm != GS_PSM_CT32 ||
            surface->scale != 1u || context.tex0.psm != GS_PSM_CT32 ||
            (surface->base & 31u) != 0u || surface->width != surface->bufferWidth * 64u ||
            surface->height % 32u != 0u)
            return false;
        const uint32_t wantWidth = std::max<uint32_t>(surface->width, state.textureWidth);
        const uint32_t wantHeight = std::max<uint32_t>(surface->height, state.textureHeight);
        if (wantWidth <= surface->width && wantHeight <= surface->height)
            return false;
        if (!batches.empty() && !flushDraws())
            return false;
        GsSurface *grown = targets->acquire(surface->base, surface->bufferWidth, surface->psm,
                                           false, wantWidth, wantHeight, error);
        if (grown == nullptr) {
            setError(std::move(error));
            return false;
        }
        surface = grown;
        return true;
    }

    // -----------------------------------------------------------------
    // Bulk fast path
    // -----------------------------------------------------------------

    // Processes a run of consecutive primitives that match the cached draw
    // state, doing the per-run validation once. Returns how many primitives
    // were consumed; the caller falls back to submit() for the rest.
    size_t submitFastRun(const GSPrimitiveBatch *const *batchList, size_t index, size_t end) {
        if (!submitCache.valid || submitTraceActive())
            return 0u;
        if (!device.valid() || !vram.attached() || batches.empty())
            return 0u;
        const DrawBatch &cached = submitCache.draw;
        if (submitCache.alphaPass || cached.snapshot || cached.feedback || cached.dateTest)
            return 0u;
        if (cached.deferredExpand && !batches.back().t8HazardValid)
            return 0u;
        const uint64_t epoch = targets->mutationEpoch();
        if (submitCache.epoch != epoch)
            return 0u;
        if (preparedColor != cached.color || preparedColorEpoch != epoch)
            return 0u;
        if (streamPrepareSurface != nullptr)
            return 0u;
        GsSurface *const color = cached.color;
        if (color == nullptr)
            return 0u;

        const GSPrimitiveBatch &first = *batchList[index];
        const GSDrawState &state = first.state;
        if (std::memcmp(&submitCache.state, &state, sizeof(GSDrawState)) != 0)
            return 0u;
        const GSContext &context = state.context;
        if (context.scissor.x0 > context.scissor.x1 || context.scissor.y0 > context.scissor.y1 ||
            !gsIsColorFramePsm(context.frame.psm))
            return 0u;
        if (state.prim.type == GS_PRIM_LINE) {
            const GsTestState lineTest = gsDecodeTest(context.test);
            if (lineTest.alphaTestEnabled && lineTest.alphaTest == kAlphaNever)
                return 0u;
        }
        // A state that folds a constant vertex alpha into the blend factor
        // depends on each primitive's vertices; handle it per primitive below.
        const GsAlphaState candidateAlpha = gsDecodeAlpha(context.alpha);
        const bool fixedAlphaEligible = !device.framebufferFetch() && state.prim.abe &&
            candidateAlpha.c == kBlendAlphaSource &&
            (!state.prim.tme || !context.tex0.tcc);
        if (!fixedAlphaEligible && submitCache.vertexAlphaFixed)
            return 0u;

        const bool spriteFast = state.prim.type == GS_PRIM_SPRITE;
        const bool fastFst = state.prim.fst;
        const bool indexedTarget = cached.indexedTarget;
        GsSurface *const lazySource = (!indexedTarget && cached.source &&
                                       targets->lazyPageSyncCapable(*cached.source))
                                          ? cached.source
                                          : nullptr;
        const float offsetX = submitCache.offsetX;
        const float offsetY = submitCache.offsetY;
        const float depthScale = submitCache.depthScale;
        if (indexedTarget) {
            if ((pendingPages & submitCache.clutPages).any())
                return 0u;
        } else if (!cached.deferredExpand &&
                   (pendingPages & submitCache.guardPages).any()) {
            return 0u;
        }

        noteTransferInterrupted();
        DrawBatch &back = batches.back();
        const bool hasDepth = targets->hasDepth();
        const bool fastPageMark = color->psm == GS_PSM_CT32 && (color->base & 31u) == 0u;
        const uint32_t colorBasePage = fastPageMark ? ((color->base >> 5u) % kGsPageCount) : 0u;
        const uint32_t colorPagesPerRow = fastPageMark ? color->bufferWidth : 0u;
        GsRegion runWritten{};
        GsPageSet runWrittenPages{};
        GsPageSet runSamplePages{};
        bool runNonPrecise = false;
        const GsClampState runClamp =
            lazySource != nullptr ? gsDecodeClamp(context.clamp) : GsClampState{};
        const bool runSampleBounded =
            lazySource == nullptr ||
            (lazySource->scale == 1u && fastFst &&
             (runClamp.wrapU <= kWrapClamp || runClamp.wrapU == kWrapRegionClamp) &&
             (runClamp.wrapV <= kWrapClamp || runClamp.wrapV == kWrapRegionClamp));
        bool runSampleFull = !runSampleBounded;
        GsRegion runSampleRegion{};
        index8::BlockBits runHazard = back.t8Hazard;
        uint32_t runVertices = 0u;
        uint32_t runTriangles = 0u;
        uint32_t runTextured = 0u;
        size_t runDrawn = 0u;
        size_t consumed = 0u;
        for (size_t i = index; i < end; ++i) {
            const GSPrimitiveBatch &prim = *batchList[i];
            if (std::memcmp(&submitCache.state, &prim.state, sizeof(GSDrawState)) != 0)
                break;
            if (fixedAlphaEligible && prim.vertexCount != 0u) {
                const uint8_t a = prim.vertices[prim.vertexCount - 1u].a;
                const bool constant = !state.prim.iip || state.prim.type == GS_PRIM_SPRITE ||
                    std::all_of(prim.vertices.begin(),
                                prim.vertices.begin() + prim.vertexCount,
                                [a](const GSVertex &v) { return v.a == a; });
                const int primFixed = (constant && a <= 0x80u) ? static_cast<int>(a) : -1;
                const bool matches = primFixed < 0
                    ? !submitCache.vertexAlphaFixed
                    : (submitCache.vertexAlphaFixed &&
                       submitCache.vertexAlphaFix == static_cast<uint8_t>(primFixed));
                if (!matches)
                    break;
            }
            if (prim.vertexCount == 0u) {
                ++consumed;
                continue;
            }
            const GsRegion written = primitiveBounds(prim);
            if (written.empty()) {
                ++consumed;
                continue;
            }
                GsPageSet writtenPages;
            if (fastPageMark) {
                const uint32_t c0 = written.x0 >> 6u;
                const uint32_t c1 = (written.x1 - 1u) >> 6u;
                const uint32_t r0 = written.y0 >> 5u;
                const uint32_t r1 = (written.y1 - 1u) >> 5u;
                for (uint32_t r = r0; r <= r1; ++r) {
                    for (uint32_t c = c0; c <= c1; ++c)
                        writtenPages.set((colorBasePage + r * colorPagesPerRow + c) % kGsPageCount);
                }
            } else {
                gsMarkPages(writtenPages, color->base, color->bufferWidth, color->psm,
                            written.width(), written.height(), written.x0, written.y0);
            }
                if (hasDepth && targets->touchesDepth(writtenPages))
                break;
            if (indexedTarget) {
                if ((writtenPages & submitCache.clutPages).any() ||
                    (runWrittenPages & submitCache.clutPages).any())
                    break;
            } else if (!cached.deferredExpand &&
                       ((writtenPages & submitCache.guardPages).any() ||
                        (runWrittenPages & submitCache.guardPages).any())) {
                break;
            }
            index8::Hazard deferredHazard;
            if (cached.deferredExpand &&
                (writtenPages & submitCache.deferredSourcePages).any()) {
                DrawBatch temp = cached;
                temp.written = written;
                temp.writtenPages = writtenPages;
                temp.overwritten = {};
                temp.prepareColor = false;
                deferredHazard = computeT8Hazard(prim, temp);
                if (!deferredHazard.valid ||
                    index8::intersects(runHazard, deferredHazard.sample))
                    break;
            }
            const uint32_t firstVertex = static_cast<uint32_t>(vertices.size());
            if (spriteFast && prim.vertexCount == 2u) {
                const GSVertex &g0 = prim.vertices[0];
                const GSVertex &g1 = prim.vertices[1];
                const size_t base = vertices.size();
                vertices.resize(base + 6u);
                GsGpuVertex corner{};
                const float gx = g1.x - offsetX;
                const float gy = g1.y - offsetY;
                corner.x = gx;
                corner.y = gy;
                corner.z = std::clamp(static_cast<float>(g1.z * depthScale), 0.0f, 1.0f);
                corner.q = g1.q;
                if (fastFst) {
                    corner.s = static_cast<float>(g1.u) / 16.0f;
                    corner.t = static_cast<float>(g1.v) / 16.0f;
                } else {
                    corner.s = g1.s;
                    corner.t = g1.t;
                }
                corner.r = static_cast<float>(g1.r) / 255.0f;
                corner.g = static_cast<float>(g1.g) / 255.0f;
                corner.b = static_cast<float>(g1.b) / 255.0f;
                corner.a = static_cast<float>(g1.a) / 255.0f;
                corner.fog = static_cast<float>(g1.fog) / 255.0f;
                const float ax = g0.x - offsetX;
                const float ay = g0.y - offsetY;
                const float bx = gx;
                const float by = gy;
                const float as = fastFst ? static_cast<float>(g0.u) / 16.0f : g0.s;
                const float at = fastFst ? static_cast<float>(g0.v) / 16.0f : g0.t;
                const float bs = corner.s;
                const float bt = corner.t;
                const float x0 = std::min(ax, bx), x1 = std::max(ax, bx);
                const float y0 = std::min(ay, by), y1 = std::max(ay, by);
                const float s0 = (ax <= bx) ? as : bs;
                const float s1 = (ax <= bx) ? bs : as;
                const float t0 = (ay <= by) ? at : bt;
                const float t1 = (ay <= by) ? bt : at;
                GsGpuVertex &va = vertices[base];
                GsGpuVertex &vb = vertices[base + 1u];
                GsGpuVertex &vc = vertices[base + 2u];
                GsGpuVertex &vd = vertices[base + 5u];
                va = corner;
                va.x = x0;
                va.y = y0;
                va.s = s0;
                va.t = t0;
                vb = va;
                vb.x = x1;
                vb.s = s1;
                vc = vb;
                vc.y = y1;
                vc.t = t1;
                vd = va;
                vd.y = y1;
                vd.t = t1;
                vertices[base + 3u] = va;
                vertices[base + 4u] = vc;
            } else {
                appendPrimitive(prim, offsetX, offsetY, depthScale);
            }
            const uint32_t addedVertices = static_cast<uint32_t>(vertices.size()) - firstVertex;
            ++consumed;
            if (addedVertices == 0u)
                continue;
            ++runDrawn;
            runVertices += addedVertices;
            runTriangles += addedVertices / 3u;
            if (state.prim.tme)
                ++runTextured;
            runWritten.merge(written);
            runWrittenPages |= writtenPages;
            if (indexedTarget) {
                // The indexed texel pages are what the draw samples from the
                // live source view; merged once after the run.
            } else if (lazySource && !runSampleFull) {
                // Conservative tap rectangle for the run's page sync. Exact
                // per-primitive filtering/clipping math is avoided here: an
                // over-estimate only copies an extra source page, while an
                // under-estimate would sample stale pixels.
                float minU = prim.vertices[0].u * (1.0f / 16.0f);
                float maxU = minU, minV = prim.vertices[0].v * (1.0f / 16.0f), maxV = minV;
                for (uint8_t vi = 1u; vi < prim.vertexCount; ++vi) {
                    const float u = prim.vertices[vi].u * (1.0f / 16.0f);
                    const float v = prim.vertices[vi].v * (1.0f / 16.0f);
                    minU = std::min(minU, u);
                    maxU = std::max(maxU, u);
                    minV = std::min(minV, v);
                    maxV = std::max(maxV, v);
                }
                const float texW = static_cast<float>(std::max<uint16_t>(state.textureWidth, 1u));
                const float texH = static_cast<float>(std::max<uint16_t>(state.textureHeight, 1u));
                const bool okBounds = std::isfinite(minU) && std::isfinite(maxU) &&
                                      std::isfinite(minV) && std::isfinite(maxV) &&
                                      std::fabs(minU) < 1.0e6f && std::fabs(maxU) < 1.0e6f &&
                                      std::fabs(minV) < 1.0e6f && std::fabs(maxV) < 1.0e6f;
                if (!okBounds) {
                    runSampleFull = true;
                } else {
                    auto tapRange = [&](float lo, float hi, uint32_t mode, float texSize,
                                        uint32_t regionMin, uint32_t regionMax, int &outLo,
                                        int &outHi) {
                        if (state.linearFilter) {
                            lo = std::floor(lo - 0.5f);
                            hi = std::ceil(hi - 0.5f);
                        } else {
                            lo = std::floor(lo);
                            hi = std::floor(hi + 1.0f / 256.0f);
                        }
                        if (mode == kWrapClamp) {
                            outLo = static_cast<int>(std::clamp(lo, 0.0f, texSize - 1.0f));
                            outHi = static_cast<int>(std::clamp(hi, 0.0f, texSize - 1.0f));
                            return true;
                        }
                        if (mode == kWrapRegionClamp) {
                            const float low = static_cast<float>(std::min(regionMin, regionMax));
                            const float high = static_cast<float>(std::max(regionMin, regionMax));
                            outLo = static_cast<int>(std::clamp(lo, low, high));
                            outHi = static_cast<int>(std::clamp(hi, low, high));
                            return true;
                        }
                        // REPEAT: wrapping across a boundary covers the full row/column.
                        if (hi - lo >= texSize - 1.0f || std::floor(lo / texSize) != std::floor(hi / texSize)) {
                            outLo = 0;
                            outHi = static_cast<int>(texSize) - 1;
                            return true;
                        }
                        const float wrap = std::floor(lo / texSize) * texSize;
                        outLo = static_cast<int>(lo - wrap);
                        outHi = static_cast<int>(hi - wrap);
                        return outLo >= 0 && outHi < static_cast<int>(texSize);
                    };
                    int loU = 0, hiU = 0, loV = 0, hiV = 0;
                    const bool fitsU = tapRange(minU, maxU, runClamp.wrapU, texW,
                                                runClamp.minU, runClamp.maxU, loU, hiU);
                    const bool fitsV = tapRange(minV, maxV, runClamp.wrapV, texH,
                                                runClamp.minV, runClamp.maxV, loV, hiV);
                    if (!fitsU || !fitsV || loU > hiU || loV > hiV || hiU >= int(lazySource->width) ||
                        hiV >= int(lazySource->height)) {
                        runSampleFull = true;
                    } else {
                        runSampleRegion.merge({static_cast<uint32_t>(loU), static_cast<uint32_t>(loV),
                                               static_cast<uint32_t>(hiU + 1),
                                               static_cast<uint32_t>(hiV + 1)});
                    }
                }
            }
            if (cached.deferredExpand) {
                if ((writtenPages & submitCache.deferredSourcePages).any()) {
                    for (size_t w = 0u; w < 8u; ++w)
                        runHazard[w] |= deferredHazard.write[w];
                }
                writtenPages.forEachSet([&](uint32_t page) {
                    const uint32_t block = page * 32u;
                    if (block < 16384u) {
                        const uint32_t word = block >> 6u;
                        const uint32_t shift = block & 63u;
                        pendingBlockBits[word] |= uint64_t{0xffffffffu} << shift;
                    }
                });
            } else if (color->psm == GS_PSM_CT32 && color->scale == 1u && fastPageMark) {
                const uint32_t bx0 = written.x0 >> 3u;
                const uint32_t bx1 = (written.x1 - 1u) >> 3u;
                const uint32_t by0 = written.y0 >> 3u;
                const uint32_t by1 = (written.y1 - 1u) >> 3u;
                for (uint32_t by = by0; by <= by1; ++by) {
                    for (uint32_t bx = bx0; bx <= bx1; ++bx) {
                        const uint32_t page =
                            (colorBasePage + (by >> 2u) * colorPagesPerRow + (bx >> 3u)) &
                            (kGsPageCount - 1u);
                        const uint32_t block =
                            page * 32u + GSPSMCT32::blockTable32[by & 3u][bx & 7u];
                        pendingBlockBits[block >> 6u] |= uint64_t{1} << (block & 63u);
                    }
                }
            } else {
                runNonPrecise = true;
            }
        }
        if (consumed != 0u) {
            if (lazySource && runVertices != 0u) {
                if (runSampleFull) {
                    runSamplePages |= lazySource->pages;
                } else if (!runSampleRegion.empty()) {
                    gsMarkPages(runSamplePages, lazySource->base, lazySource->bufferWidth,
                                lazySource->psm, runSampleRegion.width(), runSampleRegion.height(),
                                runSampleRegion.x0, runSampleRegion.y0);
                }
            }
            stats.primitivesSubmitted += consumed;
            if (runVertices != 0u) {
                stats.primitivesDrawn += runDrawn;
                stats.trianglesDrawn += runTriangles;
                stats.texturedPrimitives += runTextured;
                back.vertexCount += runVertices;
                back.written.merge(runWritten);
                back.writtenPages |= runWrittenPages;
                if (indexedTarget)
                    back.samplePages |= submitCache.deferredSourcePages;
                if (runSamplePages.any())
                    back.samplePages |= runSamplePages;
                if (cached.deferredExpand)
                    back.t8Hazard = runHazard;
                pendingPages |= runWrittenPages;
                if (runNonPrecise)
                    pendingBlockPrecise = false;
                bool haveTarget = false;
                if (lastPendingColor == color && lastPendingIndex < pendingTargets.size() &&
                    pendingTargets[lastPendingIndex].color == color) {
                    haveTarget = true;
                } else {
                    for (size_t idx = pendingTargets.size(); idx-- > 0u;) {
                        if (pendingTargets[idx].color == color) {
                            lastPendingColor = color;
                            lastPendingIndex = idx;
                            haveTarget = true;
                            break;
                        }
                    }
                }
                if (haveTarget) {
                    pendingTargets[lastPendingIndex].pages |= runWrittenPages;
                } else {
                    pendingTargets.push_back({color, runWrittenPages});
                    lastPendingColor = color;
                    lastPendingIndex = pendingTargets.size() - 1u;
                }
            }
        }
        return consumed;
    }

    // -----------------------------------------------------------------
    // Submission
    // -----------------------------------------------------------------

    bool ensureVertexBuffer(uint32_t requiredBytes) {
        if (vertexBuffer && vertexBufferCapacity >= requiredBytes)
            return true;
        if (vertexBuffer)
            SDL_ReleaseGPUBuffer(device.handle(), vertexBuffer);
        vertexBuffer = nullptr;

        uint32_t capacity = std::max<uint32_t>(requiredBytes, 64u * 1024u);
        // Round up so a slowly growing scene does not reallocate every frame.
        capacity = (capacity + 0xffffu) & ~0xffffu;
        SDL_GPUBufferCreateInfo info{};
        info.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
        info.size = capacity;
        vertexBuffer = SDL_CreateGPUBuffer(device.handle(), &info);
        if (!vertexBuffer)
            return setError(std::string("SDL_CreateGPUBuffer(vertices): ") + SDL_GetError());
        vertexBufferCapacity = capacity;
        return true;
    }

    bool uploadVertices(SDL_GPUCommandBuffer *commands, size_t firstVertex, size_t vertexCount) {
        const uint32_t bytes =
            static_cast<uint32_t>(vertexCount * sizeof(GsGpuVertex));
        if (bytes == 0u)
            return true;
        if (!ensureVertexBuffer(bytes))
            return false;

        if (!vertexUpload || vertexUploadCapacity < bytes) {
            if (vertexUpload)
                SDL_ReleaseGPUTransferBuffer(device.handle(), vertexUpload);
            SDL_GPUTransferBufferCreateInfo info{};
            info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
            info.size = vertexBufferCapacity;
            vertexUpload = SDL_CreateGPUTransferBuffer(device.handle(), &info);
            if (!vertexUpload)
                return setError(std::string("SDL_CreateGPUTransferBuffer(vertices): ") + SDL_GetError());
            vertexUploadCapacity = info.size;
        }
        // Cycle storage still referenced by queued GPU work instead of replacing it.
        void *mapped = SDL_MapGPUTransferBuffer(device.handle(), vertexUpload, true);
        if (!mapped)
            return setError(std::string("SDL_MapGPUTransferBuffer(vertices): ") + SDL_GetError());
        std::memcpy(mapped, vertices.data() + firstVertex, bytes);
        SDL_UnmapGPUTransferBuffer(device.handle(), vertexUpload);

        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
        if (!copy)
            return setError(std::string("SDL_BeginGPUCopyPass(vertices): ") + SDL_GetError());
        const SDL_GPUTransferBufferLocation source{vertexUpload, 0u};
        const SDL_GPUBufferRegion destination{vertexBuffer, 0u, bytes};
        SDL_UploadToGPUBuffer(copy, &source, &destination, true);
        SDL_EndGPUCopyPass(copy);
        return true;
    }

    bool flushDraws(CommandBuffer ownedCommands = {}) {
        const int flushStage = profStage == 1 ? kProfFlushPrep
                                              : (profStage == 2 ? kProfFlushTex
                                              : (profStage == 3 ? kProfFlushTexPre
                                              : (profStage == 4 ? kProfFlushTexPal
                                              : (profStage == 5 ? kProfFlushSnap
                                              : (inSubmit ? kProfFlushIn : kProfFlushOut)))));
        ++profFlushCounts[flushStage];
        ProfTimer ptFlush(*this, profNanos, flushStage);
        invalidateSubmitCache();
        if (!device.valid())
            return setError("SDL GPU device is not available");
        if (batches.empty()) {
            if (textures && textures->hasPendingUploads()) {
                std::string uploadError;
                if (!textures->flushPendingUploads(uploadError))
                    return setError(std::move(uploadError));
            }
            if (textures && textures->hasPendingIndexExpansions()) {
                std::string expansionError;
                if (!textures->flushPendingIndexExpansions(expansionError))
                    return setError(std::move(expansionError));
            }
            if (textures && textures->hasPendingExpansions()) {
                std::string expansionError;
                if (!textures->flushPendingExpansions(expansionError))
                    return setError(std::move(expansionError));
            }
            if (targets && targets->hasPendingCopies()) {
                std::string copyError;
                if (!targets->flushPendingCopies(copyError))
                    return setError(std::move(copyError));
            }
            vertices.clear();
            return true;
        }

        const bool trace = traceSdlGpu();
        const bool traceFlush = trace && (batches.size() >= 64 || vertices.size() >= 4096);
        constexpr size_t kMaxBatchesPerSubmit = 4096u;
        const size_t chunkCount = (batches.size() + kMaxBatchesPerSubmit - 1u) / kMaxBatchesPerSubmit;
        const size_t pipelinesBefore = device.pipelineCount();
        if (traceFlush)
            std::fprintf(stderr,
                         "[sdlgpu] flush begin batches=%zu vertices=%zu pipelines=%zu chunks=%zu\n",
                         batches.size(), vertices.size(), pipelinesBefore, chunkCount);

        // Every target must agree with local memory before it is drawn into.
        // One surface can be referenced by hundreds of batches; refresh it once.
        std::string error;
        for (DrawBatch &batch : batches) {
            // The first queued primitive can replace every pixel an upload would supply.
            if (batch.color && batch.overwritten.contains(batch.color->needsUpload))
                batch.color->clearNeedsUpload();
        }
        std::vector<GsSurface *> refreshed;
        refreshed.reserve(std::min<size_t>(batches.size(), 64u));
        auto refreshOnce = [&](GsSurface *surface) {
            if (!surface)
                return true;
            for (GsSurface *done : refreshed)
                if (done == surface)
                    return true;
            refreshed.push_back(surface);
            // Native shared-page targets pull only the pages a batch touches.
            static const bool sLazyRefresh = tol::env::present("TOL_LAZY_REFRESH");
            if (!sLazyRefresh && targets->lazyPageSyncCapable(*surface))
                return true;
            return targets->refresh(*surface, error);
        };
        {
            ProfTimer ptRefresh(*this, profNanos, kProfRefresh);
            for (DrawBatch &batch : batches) {
                if (!refreshOnce(batch.color) || !refreshOnce(batch.source) ||
                    !refreshOnce(batch.expandSource))
                    return setError(std::move(error));
            }
        }

        // Size the shared vertex buffer once for all chunks so no chunk reallocates it while earlier
        // command buffers are in flight.
        if (!ensureVertexBuffer(static_cast<uint32_t>(vertices.size() * sizeof(GsGpuVertex))))
            return false;

        GsPageSet drawnPages;
        size_t pipelineBinds = 0u;
        size_t samplerBinds = 0u;
        for (size_t chunkBegin = 0u; chunkBegin < batches.size(); chunkBegin += kMaxBatchesPerSubmit) {
            const size_t chunkEnd = std::min(chunkBegin + kMaxBatchesPerSubmit, batches.size());
            if (!ownedCommands) {
                ownedCommands.reset(SDL_AcquireGPUCommandBuffer(device.handle()));
            }
            SDL_GPUCommandBuffer *commands = ownedCommands.get();
            if (!commands)
                return setError(std::string("SDL_AcquireGPUCommandBuffer(draw): ") + SDL_GetError());
            if (targets)
                targets->beginPatchRecording(commands);
            struct EndPatchRecordingGuard {
                GsTargetCache *cache;
                ~EndPatchRecordingGuard() {
                    if (cache)
                        cache->endPatchRecording();
                }
            } patchRecordingGuard{targets.get()};
            {
                ProfTimer ptChunk(*this, profNanos, kProfChunkSetup);
                if (chunkBegin == 0u && targets) {
                    std::string patchError;
                    if (!targets->recordPendingPatches(commands, patchError))
                        return setError(std::move(patchError));
                }
                if (chunkBegin == 0u && targets && targets->hasPendingCopies()) {
                    ProfTimer ptCopy(*this, profNanos, kProfChunkCopies);
                    std::string copyError;
                    if (!targets->recordPendingCopies(commands, copyError))
                        return setError(std::move(copyError));
                }
                if (chunkBegin == 0u && textures && textures->hasPendingUploads()) {
                    ProfTimer ptUpload(*this, profNanos, kProfChunkUploads);
                    std::string uploadError;
                    if (!textures->recordPendingUploads(commands, uploadError))
                        return setError(std::move(uploadError));
                }
                if (chunkBegin == 0u && textures && textures->hasPendingIndexExpansions()) {
                    ProfTimer ptUpload(*this, profNanos, kProfChunkUploads);
                    std::string expansionError;
                    if (!textures->recordPendingIndexExpansions(commands, expansionError))
                        return setError(std::move(expansionError));
                }
                if (chunkBegin == 0u && textures && textures->hasPendingExpansions()) {
                    ProfTimer ptUpload(*this, profNanos, kProfChunkUploads);
                    std::string expansionError;
                    if (!textures->recordPendingExpansions(commands, expansionError))
                        return setError(std::move(expansionError));
                }
                if (chunkBegin == 0u) {
                    ProfTimer ptVerts(*this, profNanos, kProfChunkVerts);
                    if (!uploadVertices(commands, 0u, vertices.size()))
                        return false;
                }
            }

            SDL_GPURenderPass *pass = nullptr;
            GsSurface *activeColor = nullptr;
            GsSurface *activeDepth = nullptr;
            SDL_GPUGraphicsPipeline *activePipeline = nullptr;
            SDL_GPUTexture *activeSamplerTexture = nullptr;
            SDL_GPUTexture *activeDateTexture = nullptr;
            SDL_GPUTexture *activePaletteTexture = nullptr;
            SDL_GPUTexture *activePlacementTexture = nullptr;
            GsPipelineKey cachedPipelineKey{};
            SDL_GPUGraphicsPipeline *cachedPipeline = nullptr;
            bool cachedPipelineValid = false;
            bool haveBlendConstant = false;
            float blendConstant = 0.0f;
            bool haveScissor = false;
            SDL_Rect activeScissor{};
            auto endPass = [&]() {
                if (pass) {
                    SDL_EndGPURenderPass(pass);
                    pass = nullptr;
                }
                activeColor = nullptr;
                activeDepth = nullptr;
                activePipeline = nullptr;
                activeSamplerTexture = nullptr;
                activeDateTexture = nullptr;
                activePaletteTexture = nullptr;
                activePlacementTexture = nullptr;
                haveBlendConstant = false;
                haveScissor = false;
            };

            {
                ProfTimer ptLoop(*this, profNanos, kProfLoopTotal);
                for (size_t index = chunkBegin; index < chunkEnd; ++index) {
                const DrawBatch &batch = batches[index];
                SDL_GPUTexture *sampledTexture = batch.source ? batch.source->texture : batch.texture;
                SDL_GPUTexture *destinationSnapshot = nullptr;
                {
                {
                const bool syncProf = profEnabled();
                const auto syncT0 = syncProf ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
                static const bool sSyncAll = tol::env::present("TOL_SYNC_ALL");
                if (batch.color && targets->lazyPageSyncCapable(*batch.color) &&
                    !batch.prepareColor) {
                    GsPageSet needed = sSyncAll ? batch.color->pages : batch.writtenPages;
                    if (batch.snapshot || batch.feedback || batch.source == batch.color)
                        needed = batch.color->pages;
                    if (targets->needsPageSync(*batch.color, needed)) {
                        endPass();
                        if (!targets->syncSurfacePages(*batch.color, needed, error, commands,
                                                       false))
                            return setError(std::move(error));
                    }
                }
                if (batch.source && batch.source != batch.color &&
                    targets->lazyPageSyncCapable(*batch.source) &&
                    (batch.samplePages.any() || sSyncAll)) {
                    const GsPageSet sampleNeeded =
                        sSyncAll ? batch.source->pages : batch.samplePages;
                    if (sampleNeeded.any() &&
                        targets->needsPageSync(*batch.source, sampleNeeded)) {
                        endPass();
                        if (!targets->syncSurfacePages(*batch.source, sampleNeeded, error,
                                                       commands, false))
                            return setError(std::move(error));
                    }
                }
                if (batch.deferredExpand && batch.expandSource &&
                    targets->lazyPageSyncCapable(*batch.expandSource) &&
                    (batch.expandPages.any() || sSyncAll)) {
                    const GsPageSet expandNeeded =
                        sSyncAll ? batch.expandSource->pages : batch.expandPages;
                    if (expandNeeded.any() &&
                        targets->needsPageSync(*batch.expandSource, expandNeeded)) {
                        endPass();
                        if (!targets->syncSurfacePages(*batch.expandSource, expandNeeded,
                                                       error, commands, false))
                            return setError(std::move(error));
                    }
                }
                {
                    std::string patchError;
                    if (!targets->recordPendingPatches(commands, patchError))
                        return setError(std::move(patchError));
                }
                if (targets->hasPendingCopies()) {
                    ProfTimer ptSyncRec(*this, profNanos, kProfSyncRecord);
                    if (!targets->recordPendingCopies(commands, error))
                        return setError(std::move(error));
                }
                if (syncProf) {
                    profNanos[kProfLoopPrepCopies] += static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - syncT0).count());
                }
                }
                if (batch.prepareColor) {
                    ProfTimer ptPrepCall(*this, profNanos, kProfLoopPrep);
                    ++prepareColorCalls;
                    if (pass) ++passPrepareBreaks;
                    endPass();
                    if (!targets->prepareColorViewDeferred(*batch.color, error, commands)) {
                        endPass();
                        return setError(std::move(error));
                    }
                    {
                        std::string patchError;
                        if (!targets->recordPendingPatches(commands, patchError)) {
                            endPass();
                            return setError(std::move(patchError));
                        }
                    }
                    if (targets->hasPendingCopies()) {
                        ProfTimer ptPrepCopy(*this, profNanos, kProfLoopPrepCopies);
                        if (!targets->recordPendingCopies(commands, error)) {
                            endPass();
                            return setError(std::move(error));
                        }
                    }
                }
                if (batch.deferredExpand &&
                    textures->deferredNeedsExpand(batch.deferredKey)) {
                    ProfTimer ptExpCall(*this, profNanos, kProfLoopExpand);
                    ++deferredExpandCalls;
                    if (pass) ++passExpandBreaks;
                    endPass();
                    const SDL_Rect expandRegion{0, 0, static_cast<int>(batch.deferredWidth),
                                                static_cast<int>(batch.deferredHeight)};
                    {
                        if (!device.recordExpandIndexed8(commands, batch.expandSource->texture,
                                                         batch.deferredPalette, batch.texture,
                                                         batch.deferredWidth, batch.deferredHeight,
                                                         expandRegion, batch.deferredPages, error)) {
                            endPass();
                            return setError(std::move(error));
                        }
                    }
                    textures->markDeferredExpanded(batch.deferredKey);
                    
                }
                if (batch.snapshot || batch.dateTest) {
                    if (batch.snapshot) {
                        ++snapshotCalls;
                        if (pass) ++passSnapshotBreaks;
                        endPass();
                        destinationSnapshot = recordSnapshot(commands, *batch.color);
                        if (!destinationSnapshot)
                            return false;
                        sampledTexture = destinationSnapshot;
                    } else if (batch.dateTest) {
                        if (pass) ++passDateBreaks;
                        GsSurface &dateSurface = *batch.color;
                        const uint32_t dateWidth = dateSurface.width * dateSurface.scale;
                        const uint32_t dateHeight = dateSurface.height * dateSurface.scale;
                        if (!dateSurface.dateSnapshot) {
                            SDL_GPUTextureCreateInfo snapshotInfo{};
                            snapshotInfo.type = SDL_GPU_TEXTURETYPE_2D;
                            snapshotInfo.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
                            snapshotInfo.width = dateWidth;
                            snapshotInfo.height = dateHeight;
                            snapshotInfo.layer_count_or_depth = 1u;
                            snapshotInfo.num_levels = 1u;
                            snapshotInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;
                            snapshotInfo.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
                            dateSurface.dateSnapshot = SDL_CreateGPUTexture(device.handle(), &snapshotInfo);
                            if (!dateSurface.dateSnapshot)
                                return setError(std::string("SDL_CreateGPUTexture(date snapshot): ") +
                                                SDL_GetError());
                            dateSurface.dateSnapshotValid = false;
                            dateSurface.dateSnapshotDirtyCells.reset();
                            dateSurface.dateSnapshotDirtyAll = false;
                        }
                        const GsRegion dateWritten{
                            std::min(batch.written.x0, dateSurface.width),
                            std::min(batch.written.y0, dateSurface.height),
                            std::min(batch.written.x1, dateSurface.width),
                            std::min(batch.written.y1, dateSurface.height)};
                        const uint32_t dateCols = (dateSurface.width + 63u) / 64u;
                        const uint32_t dateRows = (dateSurface.height + 31u) / 32u;
                        bool dateNeedsCopy = !dateSurface.dateSnapshotValid;
                        bool dateFullCopy = dateNeedsCopy;
                        GsRegion copyRect{0u, 0u, dateSurface.width, dateSurface.height};
                        if (!dateNeedsCopy && dateSurface.dateSnapshotDirtyAll) {
                            dateNeedsCopy = true;
                            dateFullCopy = true;
                        }
                        if (!dateNeedsCopy && !dateWritten.empty() && dateCols != 0u && dateRows != 0u) {
                            const uint32_t col0 = std::min(dateWritten.x0 / 64u, dateCols - 1u);
                            const uint32_t col1 = std::min((dateWritten.x1 - 1u) / 64u, dateCols - 1u);
                            const uint32_t row0 = std::min(dateWritten.y0 / 32u, dateRows - 1u);
                            const uint32_t row1 = std::min((dateWritten.y1 - 1u) / 32u, dateRows - 1u);
                            uint32_t minCol = dateCols, maxCol = 0u, minRow = dateRows, maxRow = 0u;
                            for (uint32_t row = row0; row <= row1; ++row) {
                                for (uint32_t col = col0; col <= col1; ++col) {
                                    if (!dateSurface.dateSnapshotDirtyCells.test(row * dateCols + col))
                                        continue;
                                    dateNeedsCopy = true;
                                    minCol = std::min(minCol, col);
                                    maxCol = std::max(maxCol, col);
                                    minRow = std::min(minRow, row);
                                    maxRow = std::max(maxRow, row);
                                }
                            }
                            if (dateNeedsCopy) {
                                copyRect = {minCol * 64u, minRow * 32u,
                                            std::min((maxCol + 1u) * 64u, dateSurface.width),
                                            std::min((maxRow + 1u) * 32u, dateSurface.height)};
                            }
                        }
                        if (dateNeedsCopy) {
                            ProfTimer ptDate(*this, profNanos, kProfLoopDate);
                            ++dateCopyCalls;
                            endPass();
                            SDL_GPUCopyPass *dateCopy = SDL_BeginGPUCopyPass(commands);
                            if (!dateCopy)
                                return setError(std::string("SDL_BeginGPUCopyPass(date): ") +
                                                SDL_GetError());
                            SDL_GPUTextureLocation from{};
                            from.texture = dateSurface.texture;
                            from.x = copyRect.x0 * dateSurface.scale;
                            from.y = copyRect.y0 * dateSurface.scale;
                            SDL_GPUTextureLocation to{};
                            to.texture = dateSurface.dateSnapshot;
                            to.x = from.x;
                            to.y = from.y;
                            SDL_CopyGPUTextureToTexture(
                                dateCopy, &from, &to, copyRect.width() * dateSurface.scale,
                                copyRect.height() * dateSurface.scale, 1u, true);
                            SDL_EndGPUCopyPass(dateCopy);
                            if (dateFullCopy) {
                                dateSurface.dateSnapshotDirtyCells.reset();
                                dateSurface.dateSnapshotDirtyAll = false;
                            } else if (dateCols != 0u && dateRows != 0u) {
                                const uint32_t qcol0 = std::min(copyRect.x0 / 64u, dateCols - 1u);
                                const uint32_t qcol1 = std::min((copyRect.x1 - 1u) / 64u, dateCols - 1u);
                                const uint32_t qrow0 = std::min(copyRect.y0 / 32u, dateRows - 1u);
                                const uint32_t qrow1 = std::min((copyRect.y1 - 1u) / 32u, dateRows - 1u);
                                for (uint32_t row = qrow0; row <= qrow1; ++row)
                                    for (uint32_t col = qcol0; col <= qcol1; ++col)
                                        dateSurface.dateSnapshotDirtyCells.reset(row * dateCols + col);
                            }
                            dateSurface.dateSnapshotValid = true;
                        }
                        destinationSnapshot = dateSurface.dateSnapshot;
                    }
                }
                }
                if (!pass || batch.color != activeColor || batch.depth != activeDepth) {
                    ProfTimer ptPass(*this, profNanos, kProfPassBegin);
                    if (pass) ++passTargetBreaks;
                    endPass();
                    SDL_GPUColorTargetInfo colorInfo{};
                    colorInfo.texture = batch.color->texture;
                    colorInfo.load_op = SDL_GPU_LOADOP_LOAD;
                    colorInfo.store_op = SDL_GPU_STOREOP_STORE;

                    SDL_GPUDepthStencilTargetInfo depthInfo{};
                    if (batch.depth) {
                        depthInfo.texture = batch.depth->texture;
                        // A depth surface is never read back from local memory, so
                        // the first pass that touches one starts it at the far
                        // plane: GS Z counts up towards the viewer.
                        depthInfo.load_op = batch.depth->undefined ? SDL_GPU_LOADOP_CLEAR
                                                                   : SDL_GPU_LOADOP_LOAD;
                        depthInfo.clear_depth = 0.0f;
                        depthInfo.store_op = SDL_GPU_STOREOP_STORE;
                        depthInfo.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
                        depthInfo.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
                        batch.depth->undefined = false;
                    }

                    pass = SDL_BeginGPURenderPass(commands, &colorInfo, 1u,
                                                  batch.depth ? &depthInfo : nullptr);
                    if (!pass) {
                        return setError(std::string("SDL_BeginGPURenderPass: ") + SDL_GetError());
                    }
                    activeColor = batch.color;
                    activeDepth = batch.depth;
                    ++stats.renderPasses;

                    SDL_GPUViewport viewport{};
                    viewport.x = 0.0f;
                    viewport.y = 0.0f;
                    viewport.w = static_cast<float>(batch.color->width * batch.color->scale);
                    viewport.h = static_cast<float>(batch.color->height * batch.color->scale);
                    viewport.min_depth = 0.0f;
                    viewport.max_depth = 1.0f;
                    SDL_SetGPUViewport(pass, &viewport);

                    const SDL_GPUBufferBinding binding{vertexBuffer, 0u};
                    SDL_BindGPUVertexBuffers(pass, 0u, &binding, 1u);
                }

                {
                SDL_GPUGraphicsPipeline *pipeline = nullptr;
                if (cachedPipelineValid && batch.pipeline == cachedPipelineKey) {
                    pipeline = cachedPipeline;
                } else {
                    pipeline = device.pipeline(batch.pipeline, error);
                    if (!pipeline) {
                        endPass();
                        return setError(std::move(error));
                    }
                    cachedPipelineKey = batch.pipeline;
                    cachedPipeline = pipeline;
                    cachedPipelineValid = true;
                }
                // Binding a pipeline in SDL3 recreates all four descriptor sets. Only do it
                // when the pipeline actually changes; the same applies to the sampler binding.
                if (pipeline != activePipeline) {
                    ProfTimer ptPipe(*this, profNanos, kProfPipeline);
                    SDL_BindGPUGraphicsPipeline(pass, pipeline);
                    activePipeline = pipeline;
                    // Binding a pipeline resets every descriptor set, so the
                    // sampler binding must be reissued even for the same texture.
                    activeSamplerTexture = nullptr;
                    activeDateTexture = nullptr;
                    activePaletteTexture = nullptr;
                    activePlacementTexture = nullptr;
                    haveBlendConstant = false;
                    ++pipelineBinds;
                }
                if (!haveScissor || batch.scissor.x != activeScissor.x ||
                    batch.scissor.y != activeScissor.y ||
                    batch.scissor.w != activeScissor.w ||
                    batch.scissor.h != activeScissor.h) {
                    SDL_SetGPUScissor(pass, &batch.scissor);
                    activeScissor = batch.scissor;
                    haveScissor = true;
                }
                if (batch.usesBlendConstant &&
                    (!haveBlendConstant || batch.blendConstant != blendConstant)) {
                    const SDL_FColor constant{batch.blendConstant, batch.blendConstant,
                                              batch.blendConstant, batch.blendConstant};
                    SDL_SetGPUBlendConstants(pass, constant);
                    haveBlendConstant = true;
                    blendConstant = batch.blendConstant;
                }

                SDL_GPUTexture *boundTexture = sampledTexture ? sampledTexture : dummyTexture;
                SDL_GPUTexture *boundDate = destinationSnapshot ? destinationSnapshot : dummyTexture;
                SDL_GPUTexture *boundPalette =
                    batch.paletteTexture ? batch.paletteTexture : dummyTexture;
                SDL_GPUTexture *boundPlacement = dummyTexture;
                if (batch.indexedTarget) {
                    std::string placementError;
                    boundPlacement = device.index8Placement(placementError);
                    if (!boundPlacement) {
                        endPass();
                        return setError(std::move(placementError));
                    }
                }
                if (!batch.color || !batch.color->texture || !boundTexture) {
                    endPass();
                    return setError("SDL GPU draw has no render target or sampled texture");
                }
                const bool fetch = device.framebufferFetch();
                if (boundTexture != activeSamplerTexture || (!fetch && boundDate != activeDateTexture) ||
                    boundPalette != activePaletteTexture || boundPlacement != activePlacementTexture) {
                    ProfTimer ptSamp(*this, profNanos, kProfSampler);
                    if (fetch) {
                        const SDL_GPUTextureSamplerBinding textureBindings[3] = {
                            {boundTexture, device.sampler()}, {boundPalette, device.sampler()},
                            {boundPlacement, device.sampler()}};
                        SDL_BindGPUFragmentSamplers(pass, 0u, textureBindings, 3u);
                    } else {
                        const SDL_GPUTextureSamplerBinding textureBindings[4] = {
                            {boundTexture, device.sampler()}, {boundDate, device.sampler()},
                            {boundPalette, device.sampler()}, {boundPlacement, device.sampler()}};
                        SDL_BindGPUFragmentSamplers(pass, 0u, textureBindings, 4u);
                    }
                    activeSamplerTexture = boundTexture;
                    activeDateTexture = fetch ? nullptr : boundDate;
                    activePaletteTexture = boundPalette;
                    activePlacementTexture = boundPlacement;
                    ++samplerBinds;
                }

                if (traceSdlGpuDraw())
                    std::fprintf(stderr,
                                 "[sdlgpu] draw batch=%zu first=%u count=%u pipeline=%p texture=%p vbuf=%p\n",
                                 index, batch.firstVertex, batch.vertexCount, (void *)pipeline,
                                 (void *)boundTexture, (void *)vertexBuffer);
                {
                    ProfTimer ptDraw(*this, profNanos, kProfDraw);
                    SDL_PushGPUVertexUniformData(commands, 0u, &batch.vertexUniforms,
                                                 sizeof(batch.vertexUniforms));
                    SDL_PushGPUFragmentUniformData(commands, 0u, &batch.fragmentUniforms,
                                                   sizeof(batch.fragmentUniforms));
                    SDL_DrawGPUPrimitives(pass, batch.vertexCount, 1u, batch.firstVertex, 0u);
                }
                ++stats.drawCalls;

                if (batchTraceEnabled()) {
                    std::fprintf(
                        stderr,
                        "[batch] target=%05x psm=%02x %ux%u depth=%s verts=%u tme=%d "
                        "ate=%d atst=%u aref=%.0f tfx=%u blend=%d src=%u dst=%u op=%u "
                        "mask=%x zcmp=%u zwrite=%d scissor=(%d,%d %dx%d)\n",
                        batch.color->base, batch.color->psm, batch.color->width,
                        batch.color->height, batch.depth ? "yes" : "no", batch.vertexCount,
                        (batch.fragmentUniforms.control[0] & kFragFlagTme) != 0u,
                        (batch.fragmentUniforms.control[0] & kFragFlagAte) != 0u,
                        batch.fragmentUniforms.control[1],
                        batch.fragmentUniforms.fog[3] * 255.0f,
                        batch.fragmentUniforms.control[2], batch.pipeline.blendEnabled,
                        batch.pipeline.sourceFactor, batch.pipeline.destinationFactor,
                        batch.pipeline.blendOperation, batch.pipeline.colorWriteMask,
                        batch.pipeline.depthCompare, batch.pipeline.depthWrite,
                        batch.scissor.x, batch.scissor.y, batch.scissor.w, batch.scissor.h);
                }

                {
                    targets->markDrawn(*batch.color, batch.written, &batch.writtenPages);
                }
                drawnPages |= batch.writtenPages;
                if (textures && batch.writtenPages.any())
                    textures->invalidateDeferredDraw(batch.writtenPages);
                if (textures && batch.indexedTarget)
                    textures->markDeferredSampled(batch.deferredKey);
                }
                }
            }

            {
                endPass();
                if (targets)
                    targets->endPatchRecording();
                {
                    ProfTimer ptSub(*this, profNanos, kProfSubmitCmd);
                    if (!SDL_SubmitGPUCommandBuffer(ownedCommands.release()))
                        return setError(std::string("SDL_SubmitGPUCommandBuffer(draw): ") + SDL_GetError());
                }
                ++submittedChunksSinceGpuIdle;
            }
        }
        if (trace) {
            const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
            static std::chrono::steady_clock::time_point lastFlushLog{};
            const bool slow = lastFlushLog.time_since_epoch().count() != 0 &&
                std::chrono::duration<double, std::milli>(now - lastFlushLog).count() >= 5.0;
            if (traceFlush || slow)
                std::fprintf(stderr,
                             "[sdlgpu] flush done batches=%zu vertices=%zu pipelines=%zu(+%zu) chunks=%zu "
                             "pipelineBinds=%zu samplerBinds=%zu\n",
                             batches.size(), vertices.size(), device.pipelineCount(),
                             device.pipelineCount() - pipelinesBefore, chunkCount, pipelineBinds,
                             samplerBinds);
            lastFlushLog = now;
        }
        {
            if (textures && drawnPages.any())
                textures->invalidateCachedDraw(drawnPages);
            GsSurface *lastPreparedColor = batches.empty() ? nullptr : batches.back().color;
            clearBatches();
            if (lastPreparedColor) {
                preparedColor = lastPreparedColor;
                preparedColorEpoch = targets->mutationEpoch();
            }
            vertices.clear();
        }

        const uint32_t syncInterval = gpuSyncInterval();
        if (submittedChunksSinceGpuIdle >= syncInterval) {
            submittedChunksSinceGpuIdle = 0u;
            ProfTimer ptIdle(*this, profNanos, kProfWaitIdle);
            if (!SDL_WaitForGPUIdle(device.handle()))
                return setError(std::string("SDL_WaitForGPUIdle: ") + SDL_GetError());
        }
        return true;
    }

    bool clearSurface(GsSurface &surface, float r, float g, float b, float a) {
        SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device.handle());
        if (!commands)
            return setError(std::string("SDL_AcquireGPUCommandBuffer(clear): ") + SDL_GetError());
        SDL_GPUColorTargetInfo info{};
        info.texture = surface.texture;
        info.load_op = SDL_GPU_LOADOP_CLEAR;
        info.store_op = SDL_GPU_STOREOP_STORE;
        info.clear_color = SDL_FColor{r, g, b, a};
        SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &info, 1u, nullptr);
        if (!pass) {
            SDL_CancelGPUCommandBuffer(commands);
            return setError(std::string("SDL_BeginGPURenderPass(clear): ") + SDL_GetError());
        }
        SDL_EndGPURenderPass(pass);
        SDL_SubmitGPUCommandBuffer(commands);
        // A clear covers the whole surface and supersedes any pending upload.
        surface.clearNeedsUpload();
        surface.cpuPatches.clear();
        targets->markDrawn(surface, surface.wholeRegion());
        return true;
    }

    // -----------------------------------------------------------------
    // Presentation
    // -----------------------------------------------------------------

    // Reads one CRT read circuit into a tightly packed RGBA8 image at `factor`
    // times its GS size. Preferring the render target over local memory is
    // what makes 4K real: nothing is downsampled on the way to the screen.
    void readCircuit(const GSPresentationRequest &request,
                     const GsDisplaySetup &setup,
                     bool halfHeightSource,
                     bool allowPreferred,
                     uint32_t factor,
                     std::vector<uint8_t> &out,
                     uint32_t &sourceFbp,
                     bool &usedPreferred) {
        const uint32_t width = setup.width * factor;
        const uint32_t height = setup.height * factor;
        out.assign(static_cast<size_t>(width) * height * 4u, 0u);

        uint32_t sourceBase = setup.fbp << 5u;
        uint32_t sourceWidth = setup.fbw;
        uint32_t sourcePsm = setup.psm;
        uint32_t originX = setup.originX;
        uint32_t originY = setup.originY;
        sourceFbp = setup.fbp;
        usedPreferred = false;

        // The frontend can point at the context frame that actually holds the
        // image when the CRTC's own DISPFB has not caught up.
        if (allowPreferred && request.hasPreferredSource &&
            request.preferredDestFbp == setup.fbp &&
            gsIsColorFramePsm(request.preferredSource.psm)) {
            sourceBase = request.preferredSource.fbp;
            sourceWidth = std::max<uint32_t>(request.preferredSource.fbw, 1u);
            sourcePsm = request.preferredSource.psm;
            originX = 0u;
            originY = 0u;
            sourceFbp = request.preferredSource.fbp;
            usedPreferred = true;
        }
        if (!gsIsColorFramePsm(sourcePsm))
            return;

        // Output row y maps to native row y/factor; the sub-row index is kept
        // so a scaled source contributes all of its detail.
        auto sourceRowFor = [&](uint32_t y) {
            const uint32_t nativeY = y / factor;
            const uint32_t sub = y % factor;
            // FFMD=1 reads a half-height buffer, so each source row covers two
            // output rows.
            const uint32_t nativeSource =
                originY + (halfHeightSource ? nativeY / 2u : nativeY);
            return nativeSource * factor + sub;
        };

        // TOL_GFX_PRESENT_FROM_MEMORY forces the local-memory path, which is
        // what the software backend reads. It answers "is the difference in
        // what was drawn, or in how it was read back for display" in one run.
        static const bool forceMemoryPath = [] {
            const char *value = tol::env::cstr("TOL_GFX_PRESENT_FROM_MEMORY");
            return value != nullptr && *value != '\0';
        }();

        GsSurface *surface = forceMemoryPath
                                 ? nullptr
                                 : targets->findColorSurface(sourceBase, sourcePsm, setup.fbw);

        // TOL_TRACE_GSFRAME=1: the read side. A surface that is undefined, or still holding pending local-memory
        // uploads, is NOT read from the GPU texture - the presenter falls back to local memory, which may not yet
        // contain the drawn pixels. That is the other half of "nothing renders".
        static const bool sTraceReads = tol::env::present("TOL_TRACE_GSFRAME");
        if (sTraceReads) {
            static uint32_t sReads = 0u;
            ++sReads;
            if (sReads <= 8u || (sReads % 60u) == 0u)
                std::fprintf(stderr,
                             "[gsread] #%u sourceBase=%u psm=%u surface=%s %ux%u fbw=%u undefined=%d "
                             "needsUpload=%d scale=%u/%u forceMem=%d\n",
                             sReads, sourceBase, sourcePsm, surface != nullptr ? "yes" : "no",
                             surface != nullptr ? surface->width : 0u, surface != nullptr ? surface->height : 0u,
                             surface != nullptr ? surface->bufferWidth : 0u,
                             (surface != nullptr && surface->undefined) ? 1 : 0,
                             (surface != nullptr && !surface->needsUpload.empty()) ? 1 : 0,
                             surface != nullptr ? surface->scale : 0u, factor, forceMemoryPath ? 1 : 0);
        }
        // Host transfers can replace a cached target without another draw.
        // Read local memory until that target has consumed the new pixels.
        if (surface && !surface->undefined && surface->scale == factor &&
            surface->needsUpload.empty()) {
            std::vector<uint8_t> scaled;
            std::string error;
            if (downloadSurfaceScaled(*surface, scaled, error)) {
                const uint32_t scaledWidth = surface->width * factor;
                const uint32_t scaledHeight = surface->height * factor;
                for (uint32_t y = 0u; y < height; ++y) {
                    const uint32_t sourceRow = sourceRowFor(y);
                    if (sourceRow >= scaledHeight)
                        break;
                    uint8_t *destination = out.data() + static_cast<size_t>(y) * width * 4u;
                    const uint8_t *source =
                        scaled.data() + static_cast<size_t>(sourceRow) * scaledWidth * 4u;
                    for (uint32_t x = 0u; x < width; ++x) {
                        const uint32_t sourceColumn = originX * factor + x;
                        if (sourceColumn >= scaledWidth)
                            break;
                        std::memcpy(destination + x * 4u, source + sourceColumn * 4u, 4u);
                        // A render target is RGBA8 whatever it represents, so
                        // it still carries the alpha the draws wrote. The GS
                        // buffer it stands for may have nowhere to keep that:
                        // CT24 has no alpha at all, and CT16 has one bit. The
                        // PCRTC blends the two circuits using this value, so
                        // handing it the leftover would tint every pixel the
                        // buffer's own format would have discarded.
                        destination[x * 4u + 3u] =
                            displayAlphaForPsm(sourcePsm, destination[x * 4u + 3u]);
                    }
                }
                return;
            }
            setError(std::move(error));
        }

        // Nothing owns the buffer on the GPU -- it was filled by transfers,
        // which is exactly how TOL shows a movie frame. Make sure any target
        // that owns part of it has resolved, then read local memory.
        GsPageSet pages;
        gsMarkPages(pages, sourceBase, sourceWidth, sourcePsm,
                    originX + setup.width, originY + setup.height);
        std::string error;
        if (!targets->resolve(pages, error))
            setError(std::move(error));

        for (uint32_t y = 0u; y < height; ++y) {
            const uint32_t sourceRow = sourceRowFor(y) / factor;
            uint8_t *destination = out.data() + static_cast<size_t>(y) * width * 4u;
            for (uint32_t x = 0u; x < width; ++x) {
                const uint32_t value =
                    vram.read(sourcePsm, sourceBase, sourceWidth, originX + x / factor, sourceRow);
                unpackDisplayColor(sourcePsm, value, destination + x * 4u);
            }
        }
    }

    // What alpha a display buffer of this PSM can actually hold.
    static uint8_t displayAlphaForPsm(uint32_t psm, uint8_t stored) {
        switch (psm & 0x3fu) {
        case GS_PSM_CT24:
            return 0u;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            // One bit, expanded the way the GS reads it back.
            return (stored >= 0x80u) ? 0x80u : 0u;
        case GS_PSM_CT32:
        default:
            return stored;
        }
    }

    // Alpha is kept, not forced opaque: the PCRTC blends the two read circuits
    // using circuit 1's alpha, so it is still live data at this point.
    static void unpackDisplayColor(uint32_t psm, uint32_t value, uint8_t *rgba) {
        if ((psm & 0x3fu) == GS_PSM_CT16 || (psm & 0x3fu) == GS_PSM_CT16S) {
            const uint32_t r = value & 31u;
            const uint32_t g = (value >> 5u) & 31u;
            const uint32_t b = (value >> 10u) & 31u;
            rgba[0] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
            rgba[1] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
            rgba[2] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
            rgba[3] = ((value & 0x8000u) != 0u) ? 0x80u : 0u;
        } else {
            rgba[0] = static_cast<uint8_t>(value);
            rgba[1] = static_cast<uint8_t>(value >> 8u);
            rgba[2] = static_cast<uint8_t>(value >> 16u);
            rgba[3] = (psm & 0x3fu) == GS_PSM_CT24
                          ? 0u
                          : static_cast<uint8_t>(value >> 24u);
        }
    }

    static uint8_t blendCircuitChannel(uint8_t source, uint8_t destination, uint32_t factor) {
        const int delta = static_cast<int>(source) - static_cast<int>(destination);
        const int result = static_cast<int>(destination) +
                           (delta * static_cast<int>(factor)) / 255;
        return static_cast<uint8_t>(std::clamp(result, 0, 255));
    }

    bool downloadSurfaceScaled(GsSurface &surface,
                               std::vector<uint8_t> &out,
                               std::string &error) {
        return targets->download(surface, out, error);
    }

    // TOL_GFX_STATS_EVERY=N prints a counter delta every N presented frames.
    // The movie path is transfer-dominated rather than draw-dominated, so
    // "how many transfers per frame and how long did the frame take" is the
    // question a profile of the whole process answers badly.
    void reportStats() {
        const uint32_t interval = statsInterval();
        if (interval == 0u || (stats.presents % interval) != 0u)
            return;

        using Clock = std::chrono::steady_clock;
        static Clock::time_point last = Clock::now();
        static SdlGpuStats previous{};
        static bool primed = false;
        const Clock::time_point now = Clock::now();
        const double seconds = std::chrono::duration<double>(now - last).count();
        last = now;
        // The first call establishes the baseline; reporting it would divide by
        // the time since this function was first entered, which is zero.
        if (!primed) {
            primed = true;
            previous = stats;
            return;
        }

        const auto delta = [](uint64_t a, uint64_t b) { return a - b; };
        static uint64_t previousBackendNanos = 0u;
        const uint64_t totalBackendNanos = backendNanos + displayNanos.load(std::memory_order_relaxed);
        const double backendSeconds =
            static_cast<double>(totalBackendNanos - previousBackendNanos) / 1e9;
        previousBackendNanos = totalBackendNanos;

        // The frontend's total includes the backend calls it makes, so its own
        // share is the difference.
        static uint64_t previousFrontendNanos = 0u;
        static uint64_t previousFrontendPackets = 0u;
        const uint64_t frontendNanos =
            g_gsFrontendPacketNanos.load(std::memory_order_relaxed);
        const uint64_t frontendPackets =
            g_gsFrontendPacketCount.load(std::memory_order_relaxed);
        // The two totals are accumulated on different threads, so the
        // subtraction can land slightly negative on a quiet interval.
        const double frontendSeconds = std::max(
            0.0, static_cast<double>(frontendNanos - previousFrontendNanos) / 1e9 - backendSeconds);
        previousFrontendNanos = frontendNanos;

        // The native image-upload path is where TOL's movie tiles arrive: one
        // DMA chain per 16x16 tile, never touching processGIFPacket.
        static uint64_t previousUploadNanos = 0u;
        static uint64_t previousUploadCount = 0u;
        const uint64_t uploadNanos = g_gsUploadNativeNanos.load(std::memory_order_relaxed);
        const uint64_t uploadCount = g_gsUploadNativeCount.load(std::memory_order_relaxed);
        const double uploadSeconds =
            static_cast<double>(uploadNanos - previousUploadNanos) / 1e9;
        previousUploadNanos = uploadNanos;

        // The movie path. get-picture contains write-frame, so the difference
        // is decode; demux is the ring feed that precedes both.
        auto sample = [&seconds](std::atomic<uint64_t> &nanos, std::atomic<uint64_t> &count,
                                 uint64_t &previousNanos, uint64_t &outCount) {
            (void)seconds;
            const uint64_t currentNanos = nanos.load(std::memory_order_relaxed);
            outCount = count.load(std::memory_order_relaxed);
            const double elapsed = static_cast<double>(currentNanos - previousNanos) / 1e9;
            previousNanos = currentNanos;
            return elapsed;
        };
        static uint64_t previousGetPictureNanos = 0u, previousGetPictureCount = 0u;
        static uint64_t previousWriteFrameNanos = 0u, previousWriteFrameCount = 0u;
        static uint64_t previousDemuxNanos = 0u, previousDemuxCount = 0u;
        uint64_t getPictureCount = 0u, writeFrameCount = 0u, demuxCount = 0u;
        const double getPictureSeconds =
            sample(g_mpegGetPictureNanos, g_mpegGetPictureCount, previousGetPictureNanos, getPictureCount);
        const double writeFrameSeconds =
            sample(g_mpegWriteFrameNanos, g_mpegWriteFrameCount, previousWriteFrameNanos, writeFrameCount);
        const double demuxSeconds =
            sample(g_mpegDemuxNanos, g_mpegDemuxCount, previousDemuxNanos, demuxCount);
        static uint64_t previousRefusedCount = 0u;
        const uint64_t refusedCount = g_mpegDemuxRefusedCount.load(std::memory_order_relaxed);
        static uint64_t previousDispatchCount = 0u;
        const uint64_t dispatchCount = g_eeGuestDispatchCount.load(std::memory_order_relaxed);
        static uint64_t previousThrowCount = 0u;
        const uint64_t throwCount = g_eeTransferThrowCount.load(std::memory_order_relaxed);
        static uint64_t previousSuspendCount = 0u;
        const uint64_t suspendCount = g_eeTransferSuspendCount.load(std::memory_order_relaxed);
        static uint64_t previousRunLoopCount = 0u;
        const uint64_t runLoopCount = g_eeRunLoopIterations.load(std::memory_order_relaxed);
        static uint64_t previousRunLoopResumeCount = 0u;
        const uint64_t runLoopResumeCount = g_eeRunLoopResumeCount.load(std::memory_order_relaxed);
        static uint64_t previousPumpCount = 0u;
        const uint64_t pumpCount = g_eeProcessPendingEventsCount.load(std::memory_order_relaxed);
        static uint64_t previousEnterGuestCount = 0u;
        const uint64_t enterGuestCount = g_eeEnterGuestCount.load(std::memory_order_relaxed);

        std::fprintf(stderr,
                     "[gfx] %.1f fps (backend %.0f%% of wall) over %u frames | transfers=%llu (%llu KiB, "
                     "%llu forced flushes) draws=%llu passes=%llu | resolves=%llu "
                     "(%llu Kpx) refreshes=%llu (%llu Kpx) | tex builds=%llu "
                     "(%llu Ktexels) bound-live=%llu feedback-copies=%llu | tex-inval draw=%llu write=%llu | "
                     "partial-updates=%llu (%llu Ktexels) | gif packets=%llu frontend=%.0f%% | "
                     "native-uploads=%llu upload-path=%.0f%%\n"
                     "  movie: get-picture=%llu (%.0f%%) write-frame=%llu (%.0f%%) "
                     "demux=%llu (%.0f%%) refused=%llu es-buffer-peak=%lluKiB | threads: demux=%u get-picture=%u"
                     " | ee-dispatches=%llu (%llu/frame) throws=%llu\n"
                     "  sched: loop=%llu (%.0f/s) resumes=%llu pumps=%llu enter-guest=%llu suspends=%llu"
                     " | presents native=%llu composed=%llu gpu-composed=%llu dual-circuit=%llu"
                     " | widened-alpha-replays=%llu interrupted-covered-transfers=%llu\n",
                     seconds > 0.0 ? static_cast<double>(interval) / seconds : 0.0,
                     seconds > 0.0 ? (backendSeconds / seconds) * 100.0 : 0.0,
                     interval,
                     static_cast<unsigned long long>(delta(stats.transfersBegun, previous.transfersBegun)),
                     static_cast<unsigned long long>(delta(stats.transferBytes, previous.transferBytes) / 1024u),
                     static_cast<unsigned long long>(delta(stats.transferFlushes, previous.transferFlushes)),
                     static_cast<unsigned long long>(delta(stats.drawCalls, previous.drawCalls)),
                     static_cast<unsigned long long>(delta(stats.renderPasses, previous.renderPasses)),
                     static_cast<unsigned long long>(delta(targetStats().colorResolves, previous.colorResolves)),
                     static_cast<unsigned long long>(delta(targetStats().resolvedPixels, previous.resolvedPixels) / 1024u),
                     static_cast<unsigned long long>(delta(targetStats().colorRefreshes, previous.colorRefreshes)),
                     static_cast<unsigned long long>(delta(targetStats().refreshedPixels, previous.refreshedPixels) / 1024u),
                     static_cast<unsigned long long>(delta(textureStats().builds, previous.textureBuilds)),
                     static_cast<unsigned long long>(delta(textureStats().texelsExpanded, previous.texelsExpanded) / 1024u),
                     static_cast<unsigned long long>(delta(stats.texturesFromLiveTargets, previous.texturesFromLiveTargets)),
                     static_cast<unsigned long long>(delta(stats.feedbackCopies, previous.feedbackCopies)),
                     static_cast<unsigned long long>(delta(textureStats().invalidationsFromDraw, previous.textureInvalidationsFromDraw)),
                     static_cast<unsigned long long>(delta(textureStats().invalidationsFromHostWrite, previous.textureInvalidationsFromHostWrite)),
                     static_cast<unsigned long long>(delta(textureStats().partialUpdates, previous.texturePartialUpdates)),
                     static_cast<unsigned long long>(delta(textureStats().texelsUpdated, previous.texelsUpdated) / 1024u),
                     static_cast<unsigned long long>(frontendPackets - previousFrontendPackets),
                     seconds > 0.0 ? (frontendSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(uploadCount - previousUploadCount),
                     seconds > 0.0 ? (uploadSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(getPictureCount - previousGetPictureCount),
                     seconds > 0.0 ? (getPictureSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(writeFrameCount - previousWriteFrameCount),
                     seconds > 0.0 ? (writeFrameSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(demuxCount - previousDemuxCount),
                     seconds > 0.0 ? (demuxSeconds / seconds) * 100.0 : 0.0,
                     static_cast<unsigned long long>(refusedCount - previousRefusedCount),
                     static_cast<unsigned long long>(
                         g_mpegPendingEsPeakBytes.load(std::memory_order_relaxed) / 1024u),
                     g_mpegDemuxThreadId.load(std::memory_order_relaxed),
                     g_mpegGetPictureThreadId.load(std::memory_order_relaxed),
                     static_cast<unsigned long long>(dispatchCount - previousDispatchCount),
                     static_cast<unsigned long long>((dispatchCount - previousDispatchCount) /
                                                     std::max<uint32_t>(1u, interval)),
                     static_cast<unsigned long long>(throwCount - previousThrowCount),
                     static_cast<unsigned long long>(runLoopCount - previousRunLoopCount),
                     seconds > 0.0 ? static_cast<double>(runLoopCount - previousRunLoopCount) / seconds : 0.0,
                     static_cast<unsigned long long>(runLoopResumeCount - previousRunLoopResumeCount),
                     static_cast<unsigned long long>(pumpCount - previousPumpCount),
                     static_cast<unsigned long long>(enterGuestCount - previousEnterGuestCount),
                     static_cast<unsigned long long>(suspendCount - previousSuspendCount),
                     static_cast<unsigned long long>(stats.nativePresents),
                     static_cast<unsigned long long>(stats.composedPresents),
                     static_cast<unsigned long long>(stats.gpuComposedPresents),
                     static_cast<unsigned long long>(stats.secondaryDisplayCircuits),
                     static_cast<unsigned long long>(stats.widenedAlphaReplays),
                     static_cast<unsigned long long>(stats.interruptedCoveredTransfers));
        if (profEnabled()) {
            static uint64_t prevPendingCopies = 0u, prevPendingPixels = 0u,
                            prevPatchCalls = 0u, prevPatchPixels = 0u;
            const auto &ts = targetStats();
            const uint64_t dCopies = ts.pendingCopyCalls - prevPendingCopies;
            const uint64_t dCopyPx = (ts.pendingCopyPixels - prevPendingPixels) / 1024u;
            const uint64_t dPatches = ts.cpuPatchCalls - prevPatchCalls;
            const uint64_t dPatchPx = (ts.cpuPatchPixels - prevPatchPixels) / 1024u;
            prevPendingCopies = ts.pendingCopyCalls;
            prevPendingPixels = ts.pendingCopyPixels;
            prevPatchCalls = ts.cpuPatchCalls;
            prevPatchPixels = ts.cpuPatchPixels;
            static const char *names[kProfCount] = {
                "submitTotal", "acquireColor", "prepareTarget", "fastPath", "texturePath",
                "tailMerge", "flushTotal", "flushRefresh", "chunkSetup", "loopPrep",
                "loopExpand", "loopDate", "passBegin", "pipeline", "sampler", "drawSubmit",
                "submitCmd", "waitIdle", "chunkCopies", "chunkUploads", "chunkVerts",
                "prepCopies", "texPre", "tryDeferred", "texAcquire", "flushInSubmit",
                "flushOutside", "loopTotal", "flushPrep", "flushTex", "flushTexPre",
                "flushTexPal", "flushSnap", "beginTransfer", "endTransfer",
                "uploadImage", "preparePresent", "displayPresent", "bulkRun",
                "syncRecord", "flushCall", "syncCall"};
            std::fprintf(stderr, "  prof(ms/interval):");
            for (int i = 0; i < kProfCount; ++i) {
                std::fprintf(stderr, " %s=%.1f", names[i], profNanos[i] / 1e6);
                profNanos[i] = 0u;
            }
            if (targetStats().cpuPatchNanos > 0u) {
            {
            GsTargetCacheStats &ts = targets->mutableStats();
            std::fprintf(stderr, "\n  profDelta: fastHits=%llu slowCalls=%llu primsSubmitted=%llu batchesSubmitted=%llu\n",
                         (unsigned long long)profFastHits, (unsigned long long)profSlowCalls,
                         (unsigned long long)stats.primitivesSubmitted,
                         (unsigned long long)stats.batches);
            profFastHits = 0u;
            profSlowCalls = 0u;
            std::fprintf(stderr, "  profDelta: pendingCopies=%llu (%llu Kpx) cpuPatches=%llu (%llu Kpx, %.1f ms) imports=%llu (%.1f ms) importPatchPx=%llu K nonPrecise=%llu refreshPatchPx=%llu K resolve=%.1f ms [hostWrite=%llu (%llu Kpx) partial=%llu (%llu Kpx) full=%llu]\n",
                         (unsigned long long)dCopies, (unsigned long long)dCopyPx,
                         (unsigned long long)dPatches, (unsigned long long)dPatchPx,
                         ts.cpuPatchNanos / 1e6, (unsigned long long)ts.importCalls,
                         ts.importNanos / 1e6,
                         (unsigned long long)(ts.importPatchPixels / 1024u),
                         (unsigned long long)ts.importNonPrecise,
                         (unsigned long long)(ts.refreshPatchPixels / 1024u),
                         ts.resolveNanos / 1e6, (unsigned long long)ts.hostWriteResolves,
                         (unsigned long long)(ts.hostWriteResolvePixels / 1024u),
                         (unsigned long long)ts.partialResolves,
                         (unsigned long long)(ts.partialResolvePixels / 1024u),
                         (unsigned long long)ts.fullResolves);
            ts.hostWriteResolves = 0u;
            ts.hostWriteResolvePixels = 0u;
            ts.partialResolves = 0u;
            ts.partialResolvePixels = 0u;
            ts.fullResolves = 0u;
            std::fprintf(stderr, "\n  flushCalls: prep=%u tex=%u texPre=%u texPal=%u snap=%u in=%u out=%u\n",
                         profFlushCounts[kProfFlushPrep], profFlushCounts[kProfFlushTex],
                         profFlushCounts[kProfFlushTexPre], profFlushCounts[kProfFlushTexPal],
                         profFlushCounts[kProfFlushSnap], profFlushCounts[kProfFlushIn],
                         profFlushCounts[kProfFlushOut]);
            for (auto &c : profFlushCounts) c = 0u;
            {
                static uint64_t prevB[5] = {};
                uint64_t *cur[5] = {&gBulkRestTicks, &gBulkBoundsTicks, &gBulkPagesTicks,
                                    &gBulkAppendTicks, &gBulkNoteTicks};
                std::fprintf(stderr, "  bulk(Mcyc): rest=%.1f bounds=%.1f pages=%.1f append=%.1f note=%.1f\n",
                             (*cur[0] - prevB[0]) / 1e6, (*cur[1] - prevB[1]) / 1e6,
                             (*cur[2] - prevB[2]) / 1e6, (*cur[3] - prevB[3]) / 1e6,
                             (*cur[4] - prevB[4]) / 1e6);
                for (int bi = 0; bi < 5; ++bi) prevB[bi] = *cur[bi];
            }
            {
                static uint64_t prevIdle = 0u, prevProc = 0u, prevProduce = 0u, prevObserve = 0u;
                static uint64_t prevKick = 0u, prevSubmitCall = 0u;
                const uint64_t idle = g_tolGsWorkerIdleNanos.load(std::memory_order_relaxed);
                const uint64_t proc = g_tolGsWorkerProcNanos.load(std::memory_order_relaxed);
                const uint64_t produce = g_tolGsProduceWaitNanos.load(std::memory_order_relaxed);
                const uint64_t observe = g_tolGsObserveWaitNanos.load(std::memory_order_relaxed);
                const uint64_t kick = g_tolGuestKickTicks.load(std::memory_order_relaxed);
                const uint64_t submitCall = g_tolGsSubmitCallTicks.load(std::memory_order_relaxed);
                std::fprintf(stderr,
                             "  worker: idle=%.1f proc=%.1f produceWait=%.1f observeWait=%.1f "
                             "guestKick=%.1f submitCall=%.1f ms/interval\n",
                             (idle - prevIdle) / 1e6, (proc - prevProc) / 1e6,
                             (produce - prevProduce) / 1e6, (observe - prevObserve) / 1e6,
                             (kick - prevKick) / 1e6, (submitCall - prevSubmitCall) / 1e6);
                prevIdle = idle;
                prevProc = proc;
                prevProduce = produce;
                prevObserve = observe;
                prevKick = kick;
                prevSubmitCall = submitCall;
            }
            ts.cpuPatchNanos = 0u;
            ts.importNanos = 0u;
            ts.resolveNanos = 0u;
            ts.importCalls = 0u;
            ts.importPatchPixels = 0u;
            ts.importNonPrecise = 0u;
            ts.refreshPatchPixels = 0u;
            }
            }
        }
        if (tol::env::present("TOL_STATS_CLASSES")) {
            std::fprintf(stderr, "  dbgFail:");
            for (int i = 0; i <= 10; ++i)
                std::fprintf(stderr, " %d=%llu", i, static_cast<unsigned long long>(dbgFail[i]));
            std::fprintf(stderr,
                         " | fastMerge=%llu slowMerge=%llu push=%llu direct=%llu expand=%llu "
                         "live=%llu feedback=%llu acquire=%llu indexedOther=%llu\n",
                         static_cast<unsigned long long>(dbgFastMerge),
                         static_cast<unsigned long long>(dbgSlowMerge),
                         static_cast<unsigned long long>(dbgPush),
                         static_cast<unsigned long long>(dbgDirectTarget),
                         static_cast<unsigned long long>(dbgDeferredExpand),
                         static_cast<unsigned long long>(dbgLiveSample),
                         static_cast<unsigned long long>(dbgFeedback),
                         static_cast<unsigned long long>(dbgTexAcquire),
                         static_cast<unsigned long long>(dbgIndexedOther));
            std::sort(dbgClasses.begin(), dbgClasses.end(),
                      [](const DbgClass &a, const DbgClass &b) { return a.count > b.count; });
            std::fprintf(stderr, "  dbgClasses=%zu:", dbgClasses.size());
            std::fprintf(stderr, " surfacesCreated=%llu pendingTargets=%zu batches=%zu",
                         static_cast<unsigned long long>(targets->mutableStats().surfacesCreated),
                         pendingTargets.size(), batches.size());
            for (size_t i = 0u; i < std::min<size_t>(dbgClasses.size(), 32u); ++i) {
                const DbgClass &e = dbgClasses[i];
                std::fprintf(stderr,
                             " [fbp=%u tme=%u tbp0=%u psm=%u type=%u abe=%u tw=%u th=%u]=%llu",
                             e.fbp, e.tme, e.tbp0, e.psm, e.type, e.abe, e.tw, e.th,
                             static_cast<unsigned long long>(e.count));
            }
            std::fprintf(stderr, "\n");
            for (auto &f : dbgFail) f = 0u;
            dbgFastMerge = dbgSlowMerge = dbgPush = 0u;
            dbgDirectTarget = dbgDeferredExpand = dbgLiveSample = dbgFeedback = 0u;
            dbgTexAcquire = dbgIndexedOther = 0u;
            dbgClasses.clear();
        }
        if (tol::env::present("TOL_STATS_CLASSES")) {
            std::sort(classStats.begin(), classStats.end(),
                      [](const ClassStat &a, const ClassStat &b) { return a.count > b.count; });
            std::fprintf(stderr, "  classes=%zu:", classStats.size());
            const size_t top = std::min<size_t>(classStats.size(), 28u);
            for (size_t i = 0u; i < top; ++i) {
                const ClassStat &e = classStats[i];
                std::fprintf(stderr, " [fbp=%u fbw=%u %ux%u tme=%u tbp0=%u psm=%u tw=%u th=%u ty=%u abe=%u]=%llu",
                             e.fbp, e.fbw, e.cw, e.ch, e.tme, e.tbp0, e.tpsm, e.tw, e.th, e.type,
                             e.abe, static_cast<unsigned long long>(e.count));
            }
            std::fprintf(stderr, "\n");
            std::fprintf(stderr, "  passes: target=%llu prepare=%llu expand=%llu snapshot=%llu date=%llu | calls prep=%llu exp=%llu snap=%llu dateCopy=%llu | pendingCopies=%llu (%llu Kpx) cpuPatches=%llu (%llu Kpx)\n",
                         (unsigned long long)passTargetBreaks, (unsigned long long)passPrepareBreaks,
                         (unsigned long long)passExpandBreaks, (unsigned long long)passSnapshotBreaks,
                         (unsigned long long)passDateBreaks, (unsigned long long)prepareColorCalls,
                         (unsigned long long)deferredExpandCalls, (unsigned long long)snapshotCalls,
                         (unsigned long long)dateCopyCalls,
                         (unsigned long long)targetStats().pendingCopyCalls,
                         (unsigned long long)(targetStats().pendingCopyPixels / 1024u),
                         (unsigned long long)targetStats().cpuPatchCalls,
                         (unsigned long long)(targetStats().cpuPatchPixels / 1024u));
            passTargetBreaks = passPrepareBreaks = passExpandBreaks = passSnapshotBreaks = passDateBreaks = 0u;
            prepareColorCalls = deferredExpandCalls = snapshotCalls = dateCopyCalls = 0u;
            std::sort(batchStats.begin(), batchStats.end(),
                      [](const ClassStat &a, const ClassStat &b) { return a.count > b.count; });
            std::fprintf(stderr, "  batches(top):");
            for (size_t i = 0u; i < std::min<size_t>(batchStats.size(), 30u); ++i) {
                const ClassStat &e = batchStats[i];
                std::fprintf(stderr, " [fbp=%u tme=%u tbp0=%u psm=%u ty=%u abe=%u]=%llu",
                             e.fbp, e.tme, e.tbp0, e.tpsm, e.type, e.abe,
                             static_cast<unsigned long long>(e.count));
            }
            std::fprintf(stderr, "\n  passesByBase:");
            std::sort(passByBase.begin(), passByBase.end(),
                      [](const auto &a, const auto &b) { return a.second > b.second; });
            for (size_t i = 0u; i < std::min<size_t>(passByBase.size(), 14u); ++i)
                std::fprintf(stderr, " %u:%llu", passByBase[i].first,
                             static_cast<unsigned long long>(passByBase[i].second));
            std::fprintf(stderr, "\n");
            std::fprintf(stderr,
                         "  dbg508 prim=%llu push=%llu fastMerge=%llu | batchKeys=%zu\n",
                         (unsigned long long)dbgPrim508, (unsigned long long)dbgPush508,
                         (unsigned long long)dbgMergeFast508, batchStats.size());
            dbgPrim508 = dbgPush508 = dbgMergeFast508 = 0u;
            batchStats.clear();
            passByBase.clear();
            classStats.clear();
        }
        if (tol::env::present("TOL_STATS_CLASSES") && !fastStats.empty()) {
            std::sort(fastStats.begin(), fastStats.end(),
                      [](const ClassStat &a, const ClassStat &b) { return a.count > b.count; });
            std::fprintf(stderr, "  fastClasses:");
            for (size_t i = 0u; i < std::min<size_t>(fastStats.size(), 16u); ++i) {
                const ClassStat &e = fastStats[i];
                std::fprintf(stderr, " [fbp=%u %ux%u tme=%u tbp0=%u psm=%u tw=%u th=%u ty=%u abe=%u]=%llu",
                             e.fbp, e.cw, e.ch, e.tme, e.tbp0, e.tpsm, e.tw, e.th, e.type, e.abe,
                             static_cast<unsigned long long>(e.count));
            }
            std::fprintf(stderr, "\n");
            fastStats.clear();
        }
        previous = stats;
        previous.textureInvalidationsFromDraw = textureStats().invalidationsFromDraw;
        previous.textureInvalidationsFromHostWrite = textureStats().invalidationsFromHostWrite;
        previous.texturePartialUpdates = textureStats().partialUpdates;
        previous.texelsUpdated = textureStats().texelsUpdated;
        previousRefusedCount = refusedCount;
        previousDispatchCount = dispatchCount;
        previousThrowCount = throwCount;
        previousSuspendCount = suspendCount;
        previousRunLoopCount = runLoopCount;
        previousRunLoopResumeCount = runLoopResumeCount;
        previousPumpCount = pumpCount;
        previousEnterGuestCount = enterGuestCount;
        previousFrontendPackets = frontendPackets;
        previousUploadCount = uploadCount;
        previousGetPictureCount = getPictureCount;
        previousWriteFrameCount = writeFrameCount;
        previousDemuxCount = demuxCount;
        previous.colorResolves = targetStats().colorResolves;
        previous.resolvedPixels = targetStats().resolvedPixels;
        previous.colorRefreshes = targetStats().colorRefreshes;
        previous.refreshedPixels = targetStats().refreshedPixels;
        previous.textureBuilds = textureStats().builds;
        previous.texelsExpanded = textureStats().texelsExpanded;
    }

    const GsTargetCacheStats &targetStats() const {
        static const GsTargetCacheStats empty{};
        return targets ? targets->stats() : empty;
    }
    const GsTextureCacheStats &textureStats() const {
        static const GsTextureCacheStats empty{};
        return textures ? textures->stats() : empty;
    }

    std::shared_ptr<PreparedFrame> leasePresentation() {
        std::unique_lock lock(presentationPool->mutex);
        presentationPool->available.wait(lock, [&] {
            return presentationPool->closing || std::any_of(presentationPool->slots.begin(),
                presentationPool->slots.end(), [](const auto &slot) { return !slot.leased; });
        });
        if (presentationPool->closing)
            throw std::runtime_error("SDL GPU presentation cancelled");
        size_t selected = presentationPool->slots.size();
        for (size_t index = 0; index < presentationPool->slots.size(); ++index) {
            auto &slot = presentationPool->slots[index];
            if (slot.leased) continue;
            if (selected == presentationPool->slots.size()) selected = index;
            if ((!slot.prepared || SDL_QueryGPUFence(device.handle(), slot.prepared)) &&
                (!slot.displayed || SDL_QueryGPUFence(device.handle(), slot.displayed))) {
                selected = index;
                break;
            }
        }
        auto result = std::make_shared<PreparedFrame>(presentationPool, selected);
        presentationPool->slots[selected].leased = true;
        return result;
    }

    void retirePresentationFences(PresentationSlot &slot) {
        for (auto **fence : {&slot.prepared, &slot.displayed}) {
            if (!*fence) continue;
            if (!SDL_WaitForGPUFences(device.handle(), true, fence, 1))
                throw std::runtime_error(std::string("SDL_WaitForGPUFences(presentation): ") + SDL_GetError());
            SDL_ReleaseGPUFence(device.handle(), *fence);
            *fence = nullptr;
        }
    }

    // A leased texture cannot be overwritten until both its CPU ticket and
    // all GPU reads are finished. Live render targets are never leased.
    bool ensurePresentSource(uint32_t width, uint32_t height) {
        if (presentSource != nullptr && presentSourceWidth == width &&
            presentSourceHeight == height)
            return true;
        if (presentSource)
            SDL_ReleaseGPUTexture(device.handle(), presentSource);
        presentSource = nullptr;
        preparingSlot->texture = nullptr;

        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = width;
        info.height = height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        presentSource = SDL_CreateGPUTexture(device.handle(), &info);
        if (!presentSource)
            return setError(std::string("SDL_CreateGPUTexture(present source): ") + SDL_GetError());
        presentSourceWidth = width;
        presentSourceHeight = height;
        preparingSlot->texture = presentSource;
        preparingSlot->width = width;
        preparingSlot->height = height;
        return true;
    }

    // GPU-side copy of a render target into the present source. No swapchain,
    // no wait, so this is safe to do while holding the backend lock.
    bool copyToPresentSource(SDL_GPUTexture *source, uint32_t width, uint32_t height) {
        if (!ensurePresentSource(width, height))
            return false;
        SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device.handle());
        if (!commands)
            return setError(std::string("SDL_AcquireGPUCommandBuffer(present copy): ") + SDL_GetError());
        SDL_GPUBlitInfo blit{};
        blit.source.texture = source;
        blit.source.w = width;
        blit.source.h = height;
        blit.destination.texture = presentSource;
        blit.destination.w = width;
        blit.destination.h = height;
        blit.load_op = SDL_GPU_LOADOP_DONT_CARE;
        blit.filter = SDL_GPU_FILTER_NEAREST;
        SDL_BlitGPUTexture(commands, &blit);
        preparingSlot->prepared = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
        if (!preparingSlot->prepared)
            return setError(std::string("SDL_SubmitGPUCommandBufferAndAcquireFence(present copy): ") + SDL_GetError());
        return true;
    }

    bool ensureScratch(ScratchTexture &scratch, uint32_t width, uint32_t height,
                       SDL_GPUTextureFormat format) {
        if (scratch.texture && scratch.width == width && scratch.height == height &&
            scratch.format == format)
            return true;
        releaseScratch(scratch);
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = format;
        info.width = width;
        info.height = height;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        scratch.texture = SDL_CreateGPUTexture(device.handle(), &info);
        if (!scratch.texture)
            return false;
        scratch.width = width;
        scratch.height = height;
        scratch.format = format;
        return true;
    }

    void releaseScratch(ScratchTexture &scratch) {
        if (scratch.texture)
            SDL_ReleaseGPUTexture(device.handle(), scratch.texture);
        scratch = {};
    }

    static void blitRegion(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *source, SdlGpuRect from,
                           SDL_GPUTexture *destination, SdlGpuRect to, SDL_GPUFilter filter,
                           SDL_GPULoadOp loadOp) {
        SDL_GPUBlitInfo blit{};
        blit.source.texture = source;
        blit.source.x = from.x;
        blit.source.y = from.y;
        blit.source.w = from.width;
        blit.source.h = from.height;
        blit.destination.texture = destination;
        blit.destination.x = to.x;
        blit.destination.y = to.y;
        blit.destination.w = to.width;
        blit.destination.h = to.height;
        blit.load_op = loadOp;
        blit.clear_color = SDL_FColor{0.0f, 0.0f, 0.0f, 1.0f};
        blit.filter = filter;
        SDL_BlitGPUTexture(commands, &blit);
    }

    // The game picture into `target` at `rect`. CLEAR, not LOAD: the bars
    // around it have to be painted, and swapchain images are recycled.
    void drawPicture(SDL_GPUCommandBuffer *commands, const PresentationSlot &slot,
                     SDL_GPUTexture *target, SdlGpuRect rect) {
        SDL_GPUTexture *source = slot.texture;
        uint32_t width = slot.width;
        uint32_t height = slot.height;
        SDL_GPUFilter filter = SDL_GPU_FILTER_LINEAR;
        if (displayOptions.filter == SdlGpuFilter::Nearest) {
            filter = SDL_GPU_FILTER_NEAREST;
        } else if (displayOptions.filter == SdlGpuFilter::Sharp) {
            if (rect.width % width == 0u && rect.height % height == 0u) {
                filter = SDL_GPU_FILTER_NEAREST;
            } else if (rect.width > width || rect.height > height) {
                // A fractional nearest scale duplicates some columns and not
                // others, which shreds one-pixel font stems. Nearest to the
                // whole multiple above the output, then bilinear down to it.
                // Per axis: with one factor, a picture stretched more across
                // than down has its bilinear pass shrink rows below half.
                constexpr uint32_t kLimit = 8192u;
                const auto factorFor = [](uint32_t output, uint32_t size) {
                    return std::max(1u, static_cast<uint32_t>(std::ceil(double(output) / size)));
                };
                const uint32_t factorX = factorFor(rect.width, width);
                const uint32_t factorY = factorFor(rect.height, height);
                if (width * factorX <= kLimit && height * factorY <= kLimit &&
                    ensureScratch(sharpTexture, width * factorX, height * factorY,
                                  SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM)) {
                    blitRegion(commands, source, {0u, 0u, width, height}, sharpTexture.texture,
                               {0u, 0u, width * factorX, height * factorY}, SDL_GPU_FILTER_NEAREST,
                               SDL_GPU_LOADOP_DONT_CARE);
                    source = sharpTexture.texture;
                    width *= factorX;
                    height *= factorY;
                }
            }
        }
        blitRegion(commands, source, {0u, 0u, width, height}, target, rect, filter,
                   SDL_GPU_LOADOP_CLEAR);
    }

    void clearTarget(SDL_GPUCommandBuffer *commands, SDL_GPUTexture *target) {
        SDL_GPUColorTargetInfo info{};
        info.texture = target;
        info.load_op = SDL_GPU_LOADOP_CLEAR;
        info.store_op = SDL_GPU_STOREOP_STORE;
        info.clear_color = SDL_FColor{0.0f, 0.0f, 0.0f, 1.0f};
        if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &info, 1u, nullptr))
            SDL_EndGPURenderPass(pass);
    }

    int gameWidescreen() const { return widescreenQuery ? widescreenQuery() : -1; }

    void applyPresentMode() {
        if (displayOptions.presentMode == appliedPresentMode)
            return;
        SDL_GPUPresentMode mode = displayOptions.presentMode;
        if (!SDL_WindowSupportsGPUPresentMode(device.handle(), window, mode))
            mode = SDL_GPU_PRESENTMODE_VSYNC;
        if (SDL_SetGPUSwapchainParameters(device.handle(), window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, mode))
            appliedPresentMode = displayOptions.presentMode;
    }

    // Fits a frame into the window, draws the overlay over it, and serves any
    // pending capture. A null slot shows the overlay over black.
    //
    // Called with the backend lock released: acquiring a swapchain texture
    // waits for the display, and holding the lock across that wait blocks
    // every Submit and transfer the EE thread makes for the whole frame.
    bool showInWindow(PresentationSlot *slot, std::string &error) {
        if (!window || (slot && !slot->texture))
            return true;
        const auto fail = [&](const char *context) {
            error = std::string(context) + SDL_GetError();
            return false;
        };
        if (slot && slot->displayed) {
            if (!SDL_WaitForGPUFences(device.handle(), true, &slot->displayed, 1))
                return fail("SDL_WaitForGPUFences(previous display): ");
            SDL_ReleaseGPUFence(device.handle(), slot->displayed);
            slot->displayed = nullptr;
        }
        applyPresentMode();

        SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(device.handle());
        if (!commands)
            return fail("SDL_AcquireGPUCommandBuffer(present): ");

        SDL_GPUTexture *swapchain = nullptr;
        uint32_t swapchainWidth = 0u;
        uint32_t swapchainHeight = 0u;
        if (!SDL_WaitAndAcquireGPUSwapchainTexture(commands, window, &swapchain,
                                                   &swapchainWidth, &swapchainHeight)) {
            SDL_CancelGPUCommandBuffer(commands);
            return fail("SDL_WaitAndAcquireGPUSwapchainTexture: ");
        }
        // Also when minimised, so an idle overlay does not retry every pump.
        lastShown = std::chrono::steady_clock::now();
        if (!swapchain || swapchainWidth == 0u || swapchainHeight == 0u) {
            // Minimised or otherwise unavailable this frame; nothing to show.
            if (!SDL_SubmitGPUCommandBuffer(commands))
                return fail("SDL_SubmitGPUCommandBuffer(minimized): ");
            return true;
        }
        const SdlGpuRect whole{0u, 0u, swapchainWidth, swapchainHeight};

        // A capture composes off screen first, since a swapchain image cannot
        // be read back.
        SDL_GPUTexture *target = swapchain;
        std::optional<CaptureRequest> capture;
        if (!captureRequests.empty() &&
            ensureScratch(compositeTexture, swapchainWidth, swapchainHeight,
                          SDL_GetGPUSwapchainTextureFormat(device.handle(), window))) {
            capture = std::move(captureRequests.front());
            captureRequests.erase(captureRequests.begin());
            target = compositeTexture.texture;
        }

        SdlGpuRect rect{};
        if (slot) {
            rect = sdlGpuDisplayRect(displayOptions, slot->width, slot->height, swapchainWidth,
                                     swapchainHeight, gameWidescreen());
            drawPicture(commands, *slot, target, rect);
        } else {
            clearTarget(commands, target);
        }
        lastRect = rect;

        SdlGpuRect captured{};
        const auto copyOut = [&](SdlGpuRect from) {
            if (from.width != 0u && ensureScratch(captureTexture, from.width, from.height,
                                                  SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM)) {
                captured = {0u, 0u, from.width, from.height};
                blitRegion(commands, target, from, captureTexture.texture, captured,
                           SDL_GPU_FILTER_NEAREST, SDL_GPU_LOADOP_DONT_CARE);
            }
        };
        if (capture && !capture->withOverlay)
            copyOut(rect);
        if (overlay)
            overlay->render(commands, target, swapchainWidth, swapchainHeight);
        if (capture && capture->withOverlay)
            copyOut(whole);
        if (target != swapchain)
            blitRegion(commands, target, whole, swapchain, whole, SDL_GPU_FILTER_NEAREST,
                       SDL_GPU_LOADOP_DONT_CARE);

        SDL_GPUFence *displayed = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
        if (!displayed)
            return fail("SDL_SubmitGPUCommandBufferAndAcquireFence(present): ");
        if (slot)
            slot->displayed = displayed;
        else
            SDL_ReleaseGPUFence(device.handle(), displayed);

        if (capture) {
            SdlGpuCapture result;
            std::string captureError;
            if (captured.width != 0u &&
                device.downloadTexture(captureTexture.texture, captured.width, captured.height,
                                       result.rgba, captureError)) {
                result.width = captured.width;
                result.height = captured.height;
            } else {
                std::fprintf(stderr, "[gfx] capture failed: %s\n",
                             captureError.empty() ? "nothing on screen" : captureError.c_str());
                result.rgba.clear();
            }
            if (capture->done)
                capture->done(std::move(result));
        }
        return true;
    }

    // Shows the last frame again under a fresh overlay, while the game shows
    // none: paused, loading, or not started yet.
    void refreshWindow() {
        PresentationSlot *slot = nullptr;
        {
            std::lock_guard lock(presentationPool->mutex);
            if (presentationPool->closing)
                return;
            if (lastDisplayedSlot < presentationPool->slots.size()) {
                PresentationSlot &candidate = presentationPool->slots[lastDisplayedSlot];
                // Leased means a new frame is on its way into it.
                if (candidate.leased)
                    return;
                if (candidate.texture) {
                    candidate.leased = true;
                    slot = &candidate;
                }
            }
        }
        std::string error;
        const bool shown = showInWindow(slot, error);
        if (slot) {
            std::lock_guard lock(presentationPool->mutex);
            slot->leased = false;
            presentationPool->available.notify_one();
        }
        if (!shown && error != lastWindowError)
            std::fprintf(stderr, "[gfx] window refresh: %s\n", error.c_str());
        lastWindowError = shown ? std::string() : error;
    }

    // Applied at the start of a presentation, an ordered point in the GS
    // command stream, so no draw of the frame in progress sees half a change.
    // Depth is never read back, so depth targets start clean at the new size.
    void applyRequestedScale() {
        const uint32_t requested = requestedScale.exchange(0u, std::memory_order_acq_rel);
        if (requested == 0u || !targets || requested == scale)
            return;
        if (!flushDraws())
            return;
        std::string error;
        if (!targets->resolveAll(error)) {
            std::fprintf(stderr, "[gfx] internal resolution stays %ux: %s\n", scale, error.c_str());
            return;
        }
        targets->setScale(requested);
        invalidateColorCache();
        scale = targets->scale();
        activeScale.store(scale, std::memory_order_release);
        std::fprintf(stderr, "[gfx] internal resolution %ux\n", scale);
    }

    // Uploads a CPU-composed frame into the present source. Only used when the
    // frame could not be taken straight from a render target.
    bool showHostPixels(const PresentationFrame &frame) {
        if (frame.pixels.empty() || frame.width == 0u || frame.height == 0u)
            return true;
        if (!ensurePresentSource(frame.width, frame.height))
            return false;

        SDL_GPUDevice *handle = device.handle();
        if (presentUpload == nullptr || presentUploadWidth != frame.width ||
            presentUploadHeight != frame.height) {
            if (presentUpload)
                SDL_ReleaseGPUTexture(handle, presentUpload);
            SDL_GPUTextureCreateInfo info{};
            info.type = SDL_GPU_TEXTURETYPE_2D;
            info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
            info.width = frame.width;
            info.height = frame.height;
            info.layer_count_or_depth = 1u;
            info.num_levels = 1u;
            info.sample_count = SDL_GPU_SAMPLECOUNT_1;
            info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
            presentUpload = SDL_CreateGPUTexture(handle, &info);
            if (!presentUpload)
                return setError(std::string("SDL_CreateGPUTexture(present): ") + SDL_GetError());
            presentUploadWidth = frame.width;
            presentUploadHeight = frame.height;
        }

        const size_t bytes = static_cast<size_t>(frame.width) * frame.height * 4u;
        SDL_GPUTransferBufferCreateInfo transferInfo{};
        transferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        transferInfo.size = static_cast<uint32_t>(bytes);
        SDL_GPUTransferBuffer *upload = SDL_CreateGPUTransferBuffer(handle, &transferInfo);
        if (!upload)
            return setError(std::string("SDL_CreateGPUTransferBuffer(present): ") + SDL_GetError());
        void *mapped = SDL_MapGPUTransferBuffer(handle, upload, false);
        if (!mapped) {
            SDL_ReleaseGPUTransferBuffer(handle, upload);
            return setError(std::string("SDL_MapGPUTransferBuffer(present): ") + SDL_GetError());
        }
        std::memcpy(mapped, frame.pixels.data(), bytes);
        SDL_UnmapGPUTransferBuffer(handle, upload);

        SDL_GPUCommandBuffer *commands = SDL_AcquireGPUCommandBuffer(handle);
        if (!commands) {
            SDL_ReleaseGPUTransferBuffer(handle, upload);
            return setError(std::string("SDL_AcquireGPUCommandBuffer(present upload): ") + SDL_GetError());
        }
        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
        if (!copy) {
            SDL_CancelGPUCommandBuffer(commands);
            SDL_ReleaseGPUTransferBuffer(handle, upload);
            return setError(std::string("SDL_BeginGPUCopyPass(present): ") + SDL_GetError());
        }
        SDL_GPUTextureTransferInfo source{};
        source.transfer_buffer = upload;
        source.pixels_per_row = frame.width;
        source.rows_per_layer = frame.height;
        SDL_GPUTextureRegion destination{};
        destination.texture = presentUpload;
        destination.w = frame.width;
        destination.h = frame.height;
        destination.d = 1u;
        SDL_UploadToGPUTexture(copy, &source, &destination, false);
        SDL_EndGPUCopyPass(copy);
        const bool submitted = SDL_SubmitGPUCommandBuffer(commands);
        SDL_ReleaseGPUTransferBuffer(handle, upload);
        if (!submitted)
            return setError(std::string("SDL_SubmitGPUCommandBuffer(present upload): ") + SDL_GetError());

        return copyToPresentSource(presentUpload, frame.width, frame.height);
    }

    // Both composition stages run on the producer; window presentation only
    // reads the completed slot and never touches mutable GS state.
    struct PresentStage {
        bool haveFrame = false;
        bool gsActive = false;
        bool native = false;
        bool download = false;
        bool dualCircuit = false;
        GsPmodeState pmode{};
        GsDisplaySetup circuit1{}, circuit2{};
        uint32_t bgcolor = 0u;
        std::vector<uint8_t> crt1;
        std::vector<uint8_t> crt2;
        PresentationFrame frame{};
    };

    bool acquireGpuComposition(const GSPresentationRequest &request, const GsPmodeState &pmode,
                               const GsDisplaySetup &circuit1, const GsDisplaySetup &circuit2,
                               bool halfHeightSource, uint32_t factor, PresentStage &stage) {
        static const char *const disabled = tol::env::cstr("TOL_GFX_DISABLE_GPU_COMPOSE");
        static const char *const fromMemory = tol::env::cstr("TOL_GFX_PRESENT_FROM_MEMORY");
        if ((disabled && *disabled && std::strcmp(disabled, "0") != 0) ||
            (fromMemory && *fromMemory) || !gsIsColorFramePsm(circuit1.psm) ||
            !gsIsColorFramePsm(circuit2.psm))
            return false;
        GsSurface *surface1 = targets->findColorSurface(circuit1.fbp << 5u, circuit1.psm);
        GsSurface *surface2 = targets->findColorSurface(circuit2.fbp << 5u, circuit2.psm);
        const auto valid = [factor](const GsSurface *surface) {
            return surface && !surface->undefined && surface->scale == factor &&
                   surface->needsUpload.empty() && surface->cpuPatches.empty();
        };
        // Mirror readCircuit's valid texture view without changing ownership or
        // importing CPU pixels. Pending transfers and aliases use its fallback.
        if (!valid(surface1) || !valid(surface2))
            return false;
        const uint32_t width = std::max(circuit1.width, circuit2.width) * factor;
        const uint32_t height = std::max(circuit1.height, circuit2.height) * factor;
        if (!ensurePresentSource(width, height))
            return false;
        GsDisplayUniforms uniforms{};
        uniforms.control[0] = factor;
        uniforms.control[1] = halfHeightSource;
        uniforms.control[2] = pmode.useFixedAlpha;
        uniforms.control[3] = pmode.blendWithBackground;
        const auto configure = [factor](uint32_t (&out)[4], const GsDisplaySetup &circuit) {
            out[0] = circuit.originX;
            out[1] = circuit.originY;
            out[2] = circuit.width * factor;
            out[3] = circuit.height * factor;
        };
        configure(uniforms.circuit1, circuit1);
        configure(uniforms.circuit2, circuit2);
        uniforms.format[0] = circuit1.psm;
        uniforms.format[1] = circuit2.psm;
        uniforms.format[2] = pmode.fixedAlpha;
        uniforms.format[3] = static_cast<uint32_t>(request.bgcolor);
        std::string error;
        if (!device.composeDisplay(surface1->texture, surface2->texture, presentSource,
                                   width, height, uniforms, preparingSlot->prepared, error)) {
            setError(std::move(error));
            return false;
        }
        PresentationFrame &frame = stage.frame;
        frame.width = width;
        frame.height = height;
        frame.displayFbp = frame.sourceFbp = circuit1.fbp;
        if (!window || gsScreenshotEnabled()) {
            // The display consumer can read its immutable slot after later GS
            // work has started, without observing either live display circuit.
            stage.download = true;
            frame.mode = GSPresentationMode::HostPixels;
            frame.rowPitchBytes = width * 4u;
        } else {
            frame.mode = GSPresentationMode::BackendNative;
            frame.rowPitchBytes = 0u;
            ++stats.nativePresents;
        }
        ++stats.gpuComposedPresents;
        stage.native = true;
        stage.haveFrame = true;
        return true;
    }

    void acquirePresentation(const GSPresentationRequest &request, PresentStage &stage) {
        PresentationFrame &frame = stage.frame;
        ++stats.presents;
        if (!flushDraws() || !device.valid())
            return;
        stage.gsActive = stats.drawCalls != previousPresentDraws ||
                         stats.transferBytes != previousPresentTransfers;
        previousPresentDraws = stats.drawCalls;
        previousPresentTransfers = stats.transferBytes;

        const GsPmodeState pmode = gsDecodePmode(request.pmode);
        const GsSmode2State smode2 = gsDecodeSmode2(request.smode2);
        const bool halfHeightSource = smode2.interlaced && smode2.frameMode;

        GsDisplaySetup circuit1 =
            gsDecodeDisplay(request.dispfb1, request.display1, pmode.enableCircuit1);
        GsDisplaySetup circuit2 =
            gsDecodeDisplay(request.dispfb2, request.display2, pmode.enableCircuit2);
        // PCRTC read source, measured on SLUS_212.01: PMODE = 0x66, so only Circuit 2 is enabled and
        // DISPFB1/DISPLAY1 must be ignored (DISPFB1 stays at the runtime default). DISPFB2 is the real
        // scanout: the guest programs it (measured: DISPFB2 = 0x1000, i.e. FBP 0 / FBW 8 / PSM CT32),
        // and FBP 0 is a genuine VRAM page - this guest double-buffers onto it - so it must never be
        // treated as "unset". Only when DISPFB names a page that has never been drawn and is not one of
        // the draw frames either is a drawn context frame substituted, which keeps a display register
        // that lags a frame from presenting stale memory.
        {
            const GSFrameReg &drawnA = request.contextFrames[0];
            const GSFrameReg &drawnB = request.contextFrames[1];
            auto pageDrawn = [&](uint32_t fbp, uint32_t psm) {
                GsSurface *surface = targets->findColorSurface(fbp << 5u, psm);
                if (surface == nullptr)
                    // DISPFB2 decodes CT32, but this guest copies its frame into page 0 with sprite strips,
                    // which may have painted that page in another colour format. Without this fallback the
                    // composed page looked "never drawn" while every texture page looked drawn, and the
                    // retarget below presented a texture instead of the frame (measured: bands of a
                    // "PRESS BUTTON" prompt and a photo thumbnail in the movie window).
                    surface = targets->findColorSurfaceAtBase(fbp << 5u);
                return surface != nullptr && !surface->undefined && surface->ownsAnything();
            };
            auto retarget = [&](GsDisplaySetup &c) {
                if (!c.valid)
                    return;
                // Honour the guest whenever the scanout page is backed by a surface that actually holds pixels:
                // its page, its PSM, its display origin. Note "a surface exists" is not enough - page 0 has one
                // that is `undefined` (never drawn into) while local memory for it is empty too, which is the
                // black-screen case this fallback exists for.
                GsSurface *displaySurface = targets->findColorSurfaceAtBase(c.fbp << 5u);
                if (displaySurface != nullptr && !displaySurface->undefined && displaySurface->ownsAnything()) {
                    if (c.fbw >= 1u && c.fbw * 64u < c.width)
                        c.width = c.fbw * 64u;
                    return;
                }
                // The scanout page has NO surface at all. Measured during the card phase: local memory for that
                // page holds 0 of 262144 bytes, so the readback this presenter falls back to has nothing to
                // show and the screen is black even though the frame was drawn on the GPU. This guest renders
                // into page 224/280 and copies into page 0, and page 0 never gets a colour surface of its own,
                // so present a draw frame that owns a full-size GPU surface instead and let the native path
                // hand that texture straight to the swapchain.
                const GSFrameReg *pick = nullptr;
                for (const GSFrameReg &candidate : request.contextFrames) {
                    // Too narrow for the CRTC read width: fbp364/fbw2 is a 128-pixel stride presented for a
                    // 512-pixel display.
                    if (candidate.fbw == 0u || candidate.fbw * 64u < c.width)
                        continue;
                    if (!gsIsColorFramePsm(candidate.psm))
                        continue;
                    GsSurface *surface = targets->findColorSurface(candidate.fbp << 5u, candidate.psm);
                    if (surface == nullptr)
                        surface = targets->findColorSurfaceAtBase(candidate.fbp << 5u);
                    if (surface == nullptr || surface->undefined || !surface->ownsAnything())
                        continue;
                    // A texture page is a fraction of the frame's height; the frame the card is drawn into is
                    // not. This is what keeps the fallback off the upload pages (measured 336..364) that used
                    // to be presented here, showing a "PRESS BUTTON" prompt and a photo thumbnail.
                    if (surface->height < c.height)
                        continue;
                    pick = &candidate;
                    break;
                }
                if (pick == nullptr) {
                    if (c.fbw >= 1u && c.fbw * 64u < c.width)
                        c.width = c.fbw * 64u;
                    return;
                }
                static const bool sTracePresent = tracePresent();
                if (sTracePresent) {
                    static uint32_t sPagePick = 0xFFFFFFFFu;
                    if (sPagePick != pick->fbp) {
                        sPagePick = pick->fbp;
                        std::fprintf(stderr,
                                     "[gspresent] page %u has no surface -> draw frame %u (fbw %u) holds it "
                                     "(ctx=[%u, %u])\n",
                                     c.fbp, pick->fbp, pick->fbw, drawnA.fbp, drawnB.fbp);
                    }
                }
                c.fbp = pick->fbp;
                if (pick->fbw != 0u)
                    c.fbw = pick->fbw;
                if (gsIsColorFramePsm(pick->psm))
                    c.psm = pick->psm;
                // The offset belongs to the page we are leaving; the frame's own geometry starts at 0,0.
                c.originX = 0u;
                c.originY = 0u;
                if (c.fbw >= 1u && c.fbw * 64u < c.width)
                    c.width = c.fbw * 64u;
            };
            retarget(circuit1);
            retarget(circuit2);
        }
        // TOL shows the same buffer on both circuits a line apart and blends
        // them 50/50, which hid interlace flicker on a TV. On a progressive
        // display it only blurs, by a native line at every internal scale.
        // Reading both at one origin leaves the blend a no-op.
        if (removeLineBlend.load(std::memory_order_relaxed) && circuit1.valid && circuit2.valid &&
            circuit1.fbp == circuit2.fbp && circuit1.psm == circuit2.psm &&
            circuit1.fbw == circuit2.fbw && circuit1.originX == circuit2.originX &&
            (circuit1.originY == circuit2.originY + 1u || circuit2.originY == circuit1.originY + 1u))
            circuit1.originY = circuit2.originY;
        if (!circuit1.valid && !circuit2.valid)
            return;
        if (circuit1.valid && circuit2.valid)
            ++stats.secondaryDisplayCircuits;

        const uint32_t factor = std::max<uint32_t>(scale, 1u);
        frame.mode = GSPresentationMode::HostPixels;

        if (circuit1.valid && circuit2.valid &&
            acquireGpuComposition(request, pmode, circuit1, circuit2, halfHeightSource, factor, stage))
            return;

        // The path that makes owning the window worth it: when a single read
        // circuit is showing a buffer a render target still holds, the frame is
        // already on the GPU at full scale and goes straight to the swapchain.
        // No readback, no CPU compose, no upload.
        // Screenshots read the CPU-composed frame, which this path skips.
        // TOL_GFX_NO_NATIVE_PRESENT=1 (diagnostic): skip the single-circuit texture shortcut so the code
        // below (TOL_PREFER_FRAME_SOURCE / the composition path) actually runs. The shortcut returns before
        // either, which made both probes silent no-ops.
        if (window != nullptr && !gsScreenshotEnabled() && circuit1.valid != circuit2.valid &&
            nativePresentEnabled()) {
            const GsDisplaySetup &only = circuit1.valid ? circuit1 : circuit2;
            GsSurface *surface = targets->findColorSurface(only.fbp << 5u, only.psm, only.fbw);
            if (surface == nullptr)
                // The page chosen above can carry a different colour format than DISPFB2 decodes to. Without
                // this the native path silently fell back to reading local memory, which is empty for a page
                // whose content exists only on the GPU (measured 0 of 262144 bytes at the card phase).
                surface = targets->findColorSurfaceAtBase(only.fbp << 5u);
            if (tracePresent()) {
                static uint32_t sNativeSkip = 0u;
                if ((sNativeSkip++ % 120u) == 0u)
                    std::fprintf(stderr,
                                 "[gspresent] native? surface=%d undefined=%d scale=%u/%u pendingUpload=%d "
                                 "patches=%zu origin=%u,%u halfHeight=%d\n",
                                 surface ? 1 : 0, (surface && !surface->undefined) ? 0 : 1,
                                 surface ? surface->scale : 0u, factor,
                                 (surface && !surface->needsUpload.empty()) ? 1 : 0,
                                 surface ? surface->cpuPatches.size() : 0u, only.originX, only.originY,
                                 halfHeightSource ? 1 : 0);
            }
            if (surface != nullptr && !surface->undefined && surface->scale == factor &&
                only.originX == 0u && only.originY == 0u && !halfHeightSource) {
                if (!surface->needsUpload.empty() || !surface->cpuPatches.empty() ||
                    (targets->lazyPageSyncCapable(*surface) &&
                     targets->needsPageSync(*surface, surface->pages))) {
                    std::string prepareError;
                    SDL_GPUCommandBuffer *cmds = SDL_AcquireGPUCommandBuffer(device.handle());
                    if (cmds) {
                        targets->beginPatchRecording(cmds);
                        bool ok = true;
                        if (!surface->needsUpload.empty() || !surface->cpuPatches.empty())
                            ok = targets->refresh(*surface, prepareError, cmds);
                        if (ok && targets->lazyPageSyncCapable(*surface) &&
                            targets->needsPageSync(*surface, surface->pages))
                            ok = targets->syncSurfacePages(*surface, surface->pages,
                                                           prepareError, cmds, true);
                        if (ok)
                            ok = targets->recordPendingPatches(cmds, prepareError);
                        targets->endPatchRecording();
                        if (ok) {
                            if (!SDL_SubmitGPUCommandBuffer(cmds))
                                ok = false;
                        } else {
                            SDL_CancelGPUCommandBuffer(cmds);
                        }
                    }
                }
            }
            if (surface != nullptr && !surface->undefined && surface->scale == factor &&
                // A page whose local memory holds pixels the texture does not (the guest's frame copy into
                // the display page is CPU-side) must go through the composition path, which uploads them.
                // The texture alone is stale and presents black: measured on the startup cards, where the
                // composed path shows the namco panel and this shortcut showed an empty page.
                surface->needsUpload.empty() &&
                // `cpuPatches` is the one that must be empty: those are real CPU-side edits that
                // would be lost. Refusing on needsUpload is what sent this to the empty readback and left the
                // card black.
                surface->cpuPatches.empty() &&
                only.originX == 0u && only.originY == 0u &&
                !halfHeightSource) {
                frame.width = only.width * factor;
                frame.height = only.height * factor;
                frame.rowPitchBytes = 0u;
                frame.displayFbp = only.fbp;
                frame.sourceFbp = only.fbp;
                frame.mode = GSPresentationMode::BackendNative;
                ++stats.nativePresents;
                copyToPresentSource(surface->texture, surface->width * factor,
                                    surface->height * factor);
                stage.native = true;
                stage.haveFrame = true;
                return;
            }
        }

        // TOL_PREFER_FRAME_SOURCE=1: diagnostic experiment. Present the page the draws actually target
        // (request.contextFrames[0]) with the display circuit's geometry, instead of DISPFB's page. This
        // distinguishes "presenter reads the wrong VRAM page" from "the drawn page is empty too".
        if (preferFrameSource()) {
            const GsDisplaySetup &geometry = circuit1.valid ? circuit1 : circuit2;
            GsDisplaySetup forced = geometry;
            forced.fbp = request.contextFrames[0].fbp;
            if (request.contextFrames[0].fbw != 0u)
                forced.fbw = request.contextFrames[0].fbw;
            forced.psm = request.contextFrames[0].psm;
            forced.originX = 0u;
            forced.originY = 0u;
            forced.valid = true;
            uint32_t forcedSource = 0u;
            bool forcedPreferred = false;
            readCircuit(request, forced, halfHeightSource, false, factor, frame.pixels, forcedSource,
                        forcedPreferred);
            frame.width = geometry.width * factor;
            frame.height = geometry.height * factor;
            frame.rowPitchBytes = frame.width * 4u;
            frame.displayFbp = forced.fbp;
            frame.sourceFbp = forcedSource;
            frame.usedPreferred = forcedPreferred;
            stage.pmode = pmode;
            stage.circuit1 = circuit1;
            stage.circuit2 = circuit2;
            stage.bgcolor = request.bgcolor;
            stage.dualCircuit = false;
            stage.haveFrame = true;
            if (tracePresent()) {
                static uint32_t sForced = 0u;
                if ((sForced++ % 30u) == 0u)
                    std::fprintf(stderr, "[gspresent] FORCED source=fbp%u fbw=%u psm=%u (display was fbp%u)\n",
                                 forced.fbp, forced.fbw, forced.psm, geometry.fbp);
            }
            return;
        }

        if (circuit1.valid && circuit2.valid) {
            uint32_t fbp1 = 0u, fbp2 = 0u;
            bool preferred1 = false, preferred2 = false;
            // Neither circuit takes the preferred-source override when both are
            // live; it exists to rescue a single stale DISPFB.
            readCircuit(request, circuit1, halfHeightSource, false, factor, stage.crt1, fbp1, preferred1);
            readCircuit(request, circuit2, halfHeightSource, false, factor, stage.crt2, fbp2, preferred2);

            frame.width = std::max(circuit1.width, circuit2.width) * factor;
            frame.height = std::max(circuit1.height, circuit2.height) * factor;
            frame.rowPitchBytes = frame.width * 4u;
            frame.displayFbp = circuit1.fbp;
            frame.sourceFbp = fbp1;
        } else {
            const GsDisplaySetup &primary = circuit1.valid ? circuit1 : circuit2;
            uint32_t sourceFbp = 0u;
            bool usedPreferred = false;
            readCircuit(request, primary, halfHeightSource, true, factor, frame.pixels,
                        sourceFbp, usedPreferred);
            frame.width = primary.width * factor;
            frame.height = primary.height * factor;
            frame.rowPitchBytes = frame.width * 4u;
            frame.displayFbp = primary.fbp;
            frame.sourceFbp = sourceFbp;
            frame.usedPreferred = usedPreferred;
        }

        stage.pmode = pmode;
        stage.circuit1 = circuit1;
        stage.circuit2 = circuit2;
        stage.bgcolor = request.bgcolor;
        stage.dualCircuit = circuit1.valid && circuit2.valid;
        stage.haveFrame = true;
    }

    void updatePerformanceTitle(bool gsActive) {
        static const bool enabled = [] {
            const char *value = tol::env::cstr("TOL_GFX_SHOW_FPS");
            return value && std::strcmp(value, "0") != 0;
        }();
        if (!enabled || !window)
            return;
        const auto now = std::chrono::steady_clock::now();
        if (titleSampleStart == std::chrono::steady_clock::time_point{}) {
            titleSampleStart = now;
            titleCompletedStart = completedRenderCounter ? completedRenderCounter() : 0u;
            return;
        }
        ++titlePresents;
        titleActiveFrames += gsActive ? 1u : 0u;
        const double seconds = std::chrono::duration<double>(now - titleSampleStart).count();
        if (seconds < 2.0)
            return;
        char title[128];
        double renders = -1.0;
        if (completedRenderCounter) {
            const uint64_t completed = completedRenderCounter();
            renders = completed >= titleCompletedStart
                ? (completed - titleCompletedStart) / seconds : 0.0;
            std::snprintf(title, sizeof(title), "TOLRecomp | %.1f render FPS | SDL GPU %.1f presents/s",
                          renders, titlePresents / seconds);
            titleCompletedStart = completed;
        } else {
            std::snprintf(title, sizeof(title), "TOLRecomp | SDL GPU: %.1f presents/s (%.1f active/s)",
                          titlePresents / seconds, titleActiveFrames / seconds);
        }
        SDL_SetWindowTitle(window, title);
        if (renders >= 0.0) {
            std::fprintf(stderr, "[present] %.2f fps, %.2f GS-active/s, %.2f renders/s over %.3f s\n",
                         titlePresents / seconds, titleActiveFrames / seconds, renders, seconds);
        } else {
            std::fprintf(stderr, "[present] %.2f fps, %.2f GS-active/s over %.3f s\n",
                         titlePresents / seconds, titleActiveFrames / seconds, seconds);
        }
        titleSampleStart = now;
        titlePresents = titleActiveFrames = 0u;
    }

    void capturePresentedFrame(const PresentationSlot &slot, uint64_t tick) {
        static const char *path = tol::env::cstr("TOL_GFX_NATIVE_CAPTURE");
        static const bool series = tol::env::present("TOL_GFX_NATIVE_CAPTURE_SERIES");
        if (!path || !*path || (nativeCaptureAttempted && !series) || !slot.texture)
            return;
        const std::string trigger = std::string(path) + ".trigger";
        FILE *request = std::fopen(trigger.c_str(), "rb");
        if (!request)
            return;
        std::fclose(request);
        nativeCaptureAttempted = true;
        std::string output = path;
        if (series) {
            // Consume each request before readback so it cannot capture every frame.
            if (std::remove(trigger.c_str()) != 0)
                return;
            output += "." + std::to_string(++nativeCaptureNumber) + ".bmp";
        }

        // Read the leased snapshot that was actually displayed, after submission.
        // A one-shot request keeps readback stalls outside steady FPS measurements.
        std::vector<uint8_t> pixels;
        std::string error;
        if (device.downloadTexture(slot.texture, slot.width, slot.height, pixels, error)) {
            std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface(
                SDL_CreateSurfaceFrom(slot.width, slot.height, SDL_PIXELFORMAT_RGBA32,
                                      pixels.data(), slot.width * 4u), SDL_DestroySurface);
            if (surface && SDL_SaveBMP(surface.get(), output.c_str())) {
                std::fprintf(stderr, "[native-capture] %s %ux%u tick=%llu completed=%llu\n",
                             output.c_str(), slot.width, slot.height,
                             static_cast<unsigned long long>(tick),
                             static_cast<unsigned long long>(completedRenderCounter ? completedRenderCounter() : 0u));
                return;
            }
            error = SDL_GetError();
        }
        std::fprintf(stderr, "[native-capture] failed: %s\n", error.c_str());
    }

    void finishPresentation(PresentStage &stage) {
        PresentationFrame &frame = stage.frame;
        if (!stage.haveFrame || stage.native)
            return;

        if (stage.dualCircuit) {
            const GsPmodeState &pmode = stage.pmode;
            const GsDisplaySetup &circuit1 = stage.circuit1;
            const GsDisplaySetup &circuit2 = stage.circuit2;
            const uint32_t factor = std::max<uint32_t>(scale, 1u);

            // Background, then circuit 2, then circuit 1 blended over the top.
            const uint8_t background[3] = {static_cast<uint8_t>(stage.bgcolor),
                                           static_cast<uint8_t>(stage.bgcolor >> 8u),
                                           static_cast<uint8_t>(stage.bgcolor >> 16u)};
            frame.pixels.assign(static_cast<size_t>(frame.rowPitchBytes) * frame.height, 0u);
            for (uint32_t y = 0u; y < frame.height; ++y) {
                uint8_t *row = frame.pixels.data() + static_cast<size_t>(y) * frame.rowPitchBytes;
                for (uint32_t x = 0u; x < frame.width; ++x) {
                    row[x * 4u] = background[0];
                    row[x * 4u + 1u] = background[1];
                    row[x * 4u + 2u] = background[2];
                    row[x * 4u + 3u] = pmode.fixedAlpha;
                }
            }

            const uint32_t width2 = circuit2.width * factor;
            const uint32_t height2 = circuit2.height * factor;
            if (!pmode.blendWithBackground) {
                for (uint32_t y = 0u; y < std::min(height2, frame.height); ++y) {
                    std::memcpy(frame.pixels.data() + static_cast<size_t>(y) * frame.rowPitchBytes,
                                stage.crt2.data() + static_cast<size_t>(y) * width2 * 4u,
                                std::min(width2, frame.width) * 4u);
                }
            }

            const uint32_t width1 = circuit1.width * factor;
            const uint32_t height1 = circuit1.height * factor;
            for (uint32_t y = 0u; y < std::min(height1, frame.height); ++y) {
                const uint8_t *source = stage.crt1.data() + static_cast<size_t>(y) * width1 * 4u;
                uint8_t *destination = frame.pixels.data() +
                                       static_cast<size_t>(y) * frame.rowPitchBytes;
                for (uint32_t x = 0u; x < std::min(width1, frame.width); ++x) {
                    // MMOD picks ALP over circuit 1's own alpha; the doubling
                    // is the GS's /128 alpha convention again.
                    const uint32_t blendFactor =
                        pmode.useFixedAlpha
                            ? pmode.fixedAlpha
                            : std::min<uint32_t>(255u, static_cast<uint32_t>(source[x * 4u + 3u]) * 2u);
                    for (int channel = 0; channel < 3; ++channel) {
                        destination[x * 4u + channel] = blendCircuitChannel(
                            source[x * 4u + channel], destination[x * 4u + channel], blendFactor);
                    }
                    if (!pmode.alphaFromCircuit2)
                        destination[x * 4u + 3u] = source[x * 4u + 3u];
                }
            }
        }

        // The screen has no alpha channel; everything above needed it live.
        for (size_t offset = 3u; offset < frame.pixels.size(); offset += 4u)
            frame.pixels[offset] = 0xffu;

        // Composed on the CPU, but this backend still owns the window, so it
        // shows the frame itself rather than handing it back.
        if (window != nullptr) {
            ++stats.composedPresents;
            showHostPixels(frame);
            // Normally the pixels are dead once shown. While screenshots are on
            // the runtime wants them too, and it is this path -- not the native
            // one -- that it latches from.
            if (!gsScreenshotEnabled()) {
                frame.pixels.clear();
                frame.rowPitchBytes = 0u;
                frame.mode = GSPresentationMode::BackendNative;
            } else {
                // Write a PNG every N composed frames. writePng() existed but had no caller after the
                // ToL adaptation, so TOL_GFX_SCREENSHOT_DIR only kept the pixels alive and produced no files.
                static uint32_t sShotIndex = 0u;
                ++sShotIndex;
                static const uint32_t kShotEvery = [] {
                    const char *value = tol::env::cstr("TOL_GFX_SCREENSHOT_EVERY");
                    const unsigned long every = value != nullptr ? std::strtoul(value, nullptr, 0) : 60ul;
                    return every == 0ul ? 1u : static_cast<uint32_t>(every);
                }();
                constexpr uint32_t kShotLimit = 400u;
                const uint32_t shots = sShotIndex / kShotEvery;
                if ((sShotIndex % kShotEvery) == 0u && shots <= kShotLimit && frame.width != 0u &&
                    frame.height != 0u) {
                    const size_t packedRow = static_cast<size_t>(frame.width) * 4u;
                    const size_t srcPitch = frame.rowPitchBytes != 0u ? frame.rowPitchBytes : packedRow;
                    if (frame.pixels.size() >= srcPitch * frame.height) {
                        tol::gfx::FrameImage image;
                        image.resize(frame.width, frame.height);
                        for (uint32_t y = 0; y < frame.height; ++y) {
                            std::memcpy(&image.rgba[static_cast<size_t>(y) * packedRow],
                                        frame.pixels.data() + static_cast<size_t>(y) * srcPitch, packedRow);
                        }
                        const char *dir = tol::env::cstr("TOL_GFX_SCREENSHOT_DIR");
                        char path[512];
                        std::snprintf(path, sizeof(path), "%s/frame_%06u.png", dir != nullptr ? dir : ".",
                                      sShotIndex);
                        std::string error;
                        if (tol::gfx::writePng(path, image, error)) {
                            std::fprintf(stderr, "[shot] %s (%ux%u) displayFbp=%u sourceFbp=%u preferred=%d\n", path,
                                         frame.width, frame.height, frame.displayFbp, frame.sourceFbp,
                                         frame.usedPreferred ? 1 : 0);
                        } else {
                            std::fprintf(stderr, "[shot] failed %s: %s\n", path, error.c_str());
                        }
                    }
                }
            }
        }
    }

    bool pumpEvents() {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT ||
                event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
                windowCloseRequested = true;
            if (overlay && overlay->handleEvent(event))
                continue;
            // Hotplug always reaches the pad; input only while the game has it.
            const bool hotplug = event.type == SDL_EVENT_GAMEPAD_ADDED ||
                                 event.type == SDL_EVENT_GAMEPAD_REMOVED;
            if (hotplug || !overlay || !overlay->capturesInput())
                pad.handleEvent(event);
        }
        const bool captured = overlay && overlay->capturesInput();
        if (overlayCaptured && !captured)
            pad.suppressHeld();
        overlayCaptured = captured;
        pad.poll(SDL_GetKeyboardState(nullptr), SDL_GetKeyboardFocus() == window && !captured);
        // Only once the game has stopped presenting: between its own frames a
        // refresh would double the presents and could hold the next one up.
        const auto now = std::chrono::steady_clock::now();
        if (overlay && overlay->wantsFrames() && now - lastGameFrame >= std::chrono::milliseconds(50) &&
            now - lastShown >= std::chrono::milliseconds(15))
            refreshWindow();
        return !windowCloseRequested;
    }

    bool createDummyTexture() {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        info.width = 1u;
        info.height = 1u;
        info.layer_count_or_depth = 1u;
        info.num_levels = 1u;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        dummyTexture = SDL_CreateGPUTexture(device.handle(), &info);
        if (!dummyTexture)
            return setError(std::string("SDL_CreateGPUTexture(placeholder): ") + SDL_GetError());
        return true;
    }
};

SdlGpuBackend::SdlGpuBackend() : m_impl(std::make_unique<Impl>()) {}

SdlGpuBackend::~SdlGpuBackend() {
    CancelPreparedPresentations();
    if (m_impl->device.valid()) {
        for (auto &slot : m_impl->presentationPool->slots) {
            for (auto *fence : {slot.prepared, slot.displayed}) {
                if (!fence) continue;
                SDL_WaitForGPUFences(m_impl->device.handle(), true, &fence, 1);
                SDL_ReleaseGPUFence(m_impl->device.handle(), fence);
            }
            if (slot.texture) SDL_ReleaseGPUTexture(m_impl->device.handle(), slot.texture);
            slot.texture = nullptr;
            slot.prepared = slot.displayed = nullptr;
        }
        m_impl->textures.reset();
        m_impl->targets.reset();
        if (m_impl->vertexBuffer)
            SDL_ReleaseGPUBuffer(m_impl->device.handle(), m_impl->vertexBuffer);
        if (m_impl->vertexUpload)
            SDL_ReleaseGPUTransferBuffer(m_impl->device.handle(), m_impl->vertexUpload);
        if (m_impl->dummyTexture)
            SDL_ReleaseGPUTexture(m_impl->device.handle(), m_impl->dummyTexture);
        for (const auto &feedback : m_impl->feedbackTextures)
            SDL_ReleaseGPUTexture(m_impl->device.handle(), feedback.texture);
        if (m_impl->presentUpload)
            SDL_ReleaseGPUTexture(m_impl->device.handle(), m_impl->presentUpload);
        for (auto *scratch : {&m_impl->sharpTexture, &m_impl->compositeTexture, &m_impl->captureTexture})
            m_impl->releaseScratch(*scratch);
        if (m_impl->window) {
            SDL_ReleaseWindowFromGPUDevice(m_impl->device.handle(), m_impl->window);
            SDL_DestroyWindow(m_impl->window);
            m_impl->window = nullptr;
        }
    }
    m_impl->device.destroy();
}

void SdlGpuBackend::Initialize(uint8_t *vram, uint32_t vramSize) {
    std::lock_guard lock(m_impl->mutex);
    tol_host_movie::bind(this);
    m_impl->vram.attach(vram, vramSize);
    m_impl->transferCommand = {};
    m_impl->patchingHostWrite = false;
    m_impl->transfer = std::make_unique<GsTransferEngine>(m_impl->vram);
    m_impl->transfer->setResolveHook([impl = m_impl.get()](const GsPageSet &pages) {
        impl->settleFor(pages);
    });
    m_impl->transfer->setInvalidateHook([impl = m_impl.get()](const GsPageSet &pages) {
        impl->invalidatePages(pages);
    });
    if (!m_impl->targets)
        m_impl->targets = std::make_unique<GsTargetCache>(m_impl->device, m_impl->vram);
    if (!m_impl->textures)
        m_impl->textures = std::make_unique<GsTextureCache>(m_impl->device, m_impl->vram,
                                                            *m_impl->targets);
    m_impl->targets->setScale(m_impl->scale);
    m_impl->targets->reset();
    m_impl->textures->reset();
}

void SdlGpuBackend::Reset() {
    std::lock_guard lock(m_impl->mutex);
    if (m_impl->targets)
        m_impl->targets->resetPatchArena();
    m_impl->clearBatches();
    m_impl->vertices.clear();
    m_impl->transferCommand = {};
    m_impl->patchingHostWrite = false;
    if (m_impl->transfer)
        m_impl->transfer->reset();
    if (m_impl->textures)
        m_impl->textures->reset();
    if (m_impl->targets)
        m_impl->targets->reset();
    m_impl->invalidateColorCache();
}

void SdlGpuBackend::Submit(const GSPrimitiveBatch &batch) {
    // TOL_HOST_MOVIE: while the host movie owns the screen, guest draw work is invisible and each submission
    // can hold the backend lock for tens of ms, which starves the movie presenter (measured: playback fell
    // from 60 to <1 fps at the guest's VU1-heavy stage). Drop the GPU submission; the guest's own VRAM model
    // is untouched and the guest keeps running. Normal play is unaffected (no movie frame -> no drop).
    if (tol_host_movie::hasFrame())
        return;
    std::lock_guard lock(m_impl->mutex);
    static const bool sHold = tol::env::present("TOL_GS_HOLD");
    const auto holdStart = sHold ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
    Impl::ScopedTimer timer(m_impl->backendNanos);
    m_impl->submit(batch);
    if (sHold) {
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - holdStart)
                              .count();
        if (ms >= 10.0)
            std::fprintf(stderr, "[gshold] Submit %.1fms\n", ms);
    }
}

void SdlGpuBackend::SubmitMany(const GSPrimitiveBatch *const *batches, size_t count) {
    // TOL_HOST_MOVIE: see Submit() - the guest's draws are not shown and their long lock holds starve the
    // movie presenter.
    if (tol_host_movie::hasFrame())
        return;
    // Lock in small chunks: one lock for a whole frame would starve the
    // presenter, one lock per primitive costs more than the submission.
    static const bool sHoldProbe = tol::env::present("TOL_GS_HOLD");
    const auto holdStart = sHoldProbe ? std::chrono::steady_clock::now()
                                      : std::chrono::steady_clock::time_point{};
    constexpr size_t kSubmitChunk = 64u;
    for (size_t chunk = 0u; chunk < count; chunk += kSubmitChunk) {
        const size_t chunkEnd = std::min(count, chunk + kSubmitChunk);
        std::lock_guard lock(m_impl->mutex);
        Impl::ScopedTimer timer(m_impl->backendNanos);
        for (size_t i = chunk; i < chunkEnd; ) {
            size_t consumed = 0u;
            {
                Impl::ProfTimer ptBulk(*m_impl, m_impl->profNanos, Impl::kProfBulkRun);
                consumed = m_impl->submitFastRun(batches, i, chunkEnd);
            }
            if (consumed != 0u) {
                i += consumed;
                continue;
            }
            m_impl->submit(*batches[i]);
            ++i;
        }
    }
    if (sHoldProbe) {
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - holdStart)
                              .count();
        if (ms >= 10.0)
            std::fprintf(stderr, "[gshold] SubmitMany %.1fms\n", ms);
    }
}

void SdlGpuBackend::BeginTransfer(const GSTransferCommand &command) {
    std::lock_guard lock(m_impl->mutex);
    Impl::ProfTimer prof(*m_impl, m_impl->profNanos, Impl::kProfBeginTransfer);
    m_impl->invalidateSubmitCache();
    if (!m_impl->transfer)
        return;
    Impl::ScopedTimer timer(m_impl->backendNanos);
    ++m_impl->stats.transfersBegun;
    // TOL_TRACE_TRANSFER=1: one line per distinct transfer shape, with how many
    // times it happened. This names the upload that should fill a texture page
    // (dbp / dpsm / rrw / rrh) even when the texel contents look empty later.
    static const bool sTraceTransfer = tol::env::present("TOL_TRACE_TRANSFER");
    if (sTraceTransfer) {
        struct Shape {
            uint32_t dir, dbp, sbp, dpsm, dbw, rrw, rrh, dsax, dsay;
            uint64_t hits;
        };
        static Shape sShapes[96] = {};
        static uint32_t sShapeCount = 0u;
        const uint32_t dir = command.direction;
        const uint32_t dbp = command.bitbltbuf.dbp, sbp = command.bitbltbuf.sbp;
        const uint32_t dpsm = command.bitbltbuf.dpsm, dbw = command.bitbltbuf.dbw;
        const uint32_t rrw = command.trxreg.rrw, rrh = command.trxreg.rrh;
        const uint32_t dsax = command.trxpos.dsax, dsay = command.trxpos.dsay;
        Shape *slot = nullptr;
        for (uint32_t i = 0u; i < sShapeCount; ++i)
            if (sShapes[i].dir == dir && sShapes[i].dbp == dbp && sShapes[i].dpsm == dpsm &&
                sShapes[i].rrw == rrw && sShapes[i].rrh == rrh && sShapes[i].dsax == dsax &&
                sShapes[i].dsay == dsay) {
                slot = &sShapes[i];
                break;
            }
        if (slot == nullptr && sShapeCount < 96u) {
            slot = &sShapes[sShapeCount++];
            *slot = {dir, dbp, sbp, dpsm, dbw, rrw, rrh, dsax, dsay, 0u};
        }
        if (slot != nullptr) {
            ++slot->hits;
            if (slot->hits <= 2u || (slot->hits % 64u) == 0u)
                std::fprintf(stderr,
                             "[xfer] frame=%u dir=%u sbp=%u dbp=%u dbw=%u dpsm=%u rrw=%u rrh=%u "
                             "dsax=%u dsay=%u px=%u hit=%llu\n",
                             watch::frameNumber(), dir, sbp, dbp, dbw, dpsm, rrw, rrh, dsax, dsay,
                             rrw * rrh, static_cast<unsigned long long>(slot->hits));
        }
    }
    m_impl->noteTransferInterrupted();
    if (command.direction == 2u) {
        if (!m_impl->flushDraws()) return;
        if (m_impl->gpuLocalCopy(command)) {
            m_impl->transferCommand = command;
            return;
        }
    }
    if (command.direction == 0u || command.direction == 2u) {
        GsPageSet pages;
        gsMarkPages(pages, command.bitbltbuf.dbp,
                    std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                    command.bitbltbuf.dpsm,
                    command.trxreg.rrw, command.trxreg.rrh,
                    command.trxpos.dsax, command.trxpos.dsay);
        bool flushed = false;
        {
            Impl::ProfTimer pt(*m_impl, m_impl->profNanos, Impl::kProfFlushTex);
            if (command.direction != 0u) {
                if (!m_impl->batches.empty())
                    ++m_impl->stats.transferFlushes;
                if (!m_impl->flushDraws())
                    return;
                flushed = true;
            } else if (m_impl->pendingDrawsTouchPages(pages)) {
                if (!m_impl->batches.empty())
                    ++m_impl->stats.transferFlushes;
                if (!m_impl->flushDraws())
                    return;
                flushed = true;
            }
        }
        {
            Impl::ProfTimer pt(*m_impl, m_impl->profNanos, Impl::kProfFlushTexPal);
        if (command.direction != 0u || command.bitbltbuf.dpsm != GS_PSM_CT32 ||
            !m_impl->targets->canPatchHostWrite(pages)) {
            GsPageSet covered;
            gsMarkCoveredPages(covered, command.bitbltbuf.dbp,
                               std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                               command.bitbltbuf.dpsm, command.trxreg.rrw, command.trxreg.rrh,
                               command.trxpos.dsax, command.trxpos.dsay);
            if (command.direction == 0u) {
                if (!m_impl->resolveHostWriteNow(pages, covered)) return;
            } else if (!m_impl->settleFor(pages, true, covered)) {
                return;
            }
            (void)flushed;
            m_impl->coveredTransferOpen = command.direction == 0u && covered.any();
        }
        }
    }
    m_impl->transferCommand = command;
    {
        Impl::ProfTimer pt(*m_impl, m_impl->profNanos, Impl::kProfEndTransfer);
        m_impl->transfer->begin(command);
    }
    if (watch::active() && (command.direction == 2u || command.direction == 1u)) {
        GsPageSet touched;
        gsMarkPages(touched, command.bitbltbuf.dbp, std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                    command.bitbltbuf.dpsm, command.trxreg.rrw, command.trxreg.rrh,
                    command.trxpos.dsax, command.trxpos.dsay);
        char detail[192];
        std::snprintf(detail, sizeof(detail), "dir=%u sbp=%u dbp=%u dpsm=%u rrw=%u rrh=%u dsax=%u dsay=%u",
                      command.direction, command.bitbltbuf.sbp, command.bitbltbuf.dbp,
                      command.bitbltbuf.dpsm, command.trxreg.rrw, command.trxreg.rrh,
                      command.trxpos.dsax, command.trxpos.dsay);
        watch::report(command.direction == 2u ? "localcopy" : "tolocal", touched, true, detail);
    }
}

void SdlGpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes) {
    std::lock_guard lock(m_impl->mutex);
    Impl::ProfTimer prof(*m_impl, m_impl->profNanos, Impl::kProfUploadImage);
    m_impl->invalidateSubmitCache();
    Impl::ScopedTimer timer(m_impl->backendNanos);
    m_impl->stats.transferBytes += sizeBytes;
    if (!m_impl->transfer) return;
    const auto before = m_impl->transfer->snapshot();
    const auto &command = m_impl->transferCommand;
    GsPageSet pages, covered;
    if (before.direction == 0u && before.totalPixels != 0u &&
        command.bitbltbuf.dpsm == GS_PSM_CT32 && data && sizeBytes != 0u) {
        gsMarkPages(pages, command.bitbltbuf.dbp,
                    std::max<uint32_t>(command.bitbltbuf.dbw, 1u), GS_PSM_CT32,
                    command.trxreg.rrw, command.trxreg.rrh,
                    command.trxpos.dsax, command.trxpos.dsay);
        // Draws can occur between IMAGE fragments, so recheck ownership at
        // each payload before any CPU bytes change.
        {
            Impl::ProfTimer pt(*m_impl, m_impl->profNanos, Impl::kProfLoopPrep);
            if (m_impl->pendingDrawsTouchPages(pages) && !m_impl->flushDraws()) return;
        }
        {
            Impl::ProfTimer pt(*m_impl, m_impl->profNanos, Impl::kProfFlushSnap);
            m_impl->patchingHostWrite = m_impl->targets->canPatchHostWrite(pages);
        }
        gsMarkCoveredPages(covered, command.bitbltbuf.dbp,
                           std::max<uint32_t>(command.bitbltbuf.dbw, 1u), GS_PSM_CT32,
                           command.trxreg.rrw, command.trxreg.rrh,
                           command.trxpos.dsax, command.trxpos.dsay);
        {
            Impl::ProfTimer pt(*m_impl, m_impl->profNanos, Impl::kProfTexPre);
            if (!m_impl->patchingHostWrite) {
                if (!m_impl->resolveHostWriteNow(pages, covered)) return;
                m_impl->coveredTransferOpen = m_impl->coveredTransferOpen || covered.any();
            }
        }
    }
    {
        Impl::ProfTimer pt(*m_impl, m_impl->profNanos, Impl::kProfFlushPrep);
        m_impl->transfer->upload(data, sizeBytes);
    }
    {
        Impl::ProfTimer pt(*m_impl, m_impl->profNanos, Impl::kProfFlushTexPre);
        if (m_impl->textures)
            m_impl->textures->noteImageUpload(command, data, sizeBytes);
    }
    // TOL_PALETTE_EXPAND16=1 (TEMPORARY DIAGNOSTIC): the card palette arrives as an
    // 8x2 upload (16 entries) while the texture is bound PSMT8, so every index >= 16
    // reads past the written rows and gets 0. The reference uploads the 16x16
    // (256-entry) twin instead. This synthesises the 256-entry grey ramp at the same
    // destination, in CSM1 storage order, so "the palette size is the whole story"
    // can be measured instead of argued.
    {
        static const bool sExpand16 = tol::env::present("TOL_PALETTE_EXPAND16");
        if (sExpand16 && command.direction == 0u &&
            command.bitbltbuf.dpsm == GS_PSM_CT32 && command.trxreg.rrw == 8u &&
            command.trxreg.rrh == 2u) {
            const auto swap34 = [](uint32_t i) {
                return (i & ~0x18u) | ((i & 0x08u) << 1u) | ((i & 0x10u) >> 1u);
            };
            for (uint32_t j = 0u; j < 256u; ++j) {
                const uint32_t s = swap34(j);
                m_impl->vram.write(GS_PSM_CT32, command.bitbltbuf.dbp, 1u, s & 0xFu, s >> 4u,
                                   0x80000000u | (j * 0x00010101u));
            }
            GsPageSet palPages;
            gsMarkPages(palPages, command.bitbltbuf.dbp, 1u, GS_PSM_CT32, 16u, 16u);
            m_impl->invalidatePages(palPages);
            static uint32_t sRamps = 0u;
            std::fprintf(stderr, "[palexpand] #%u dbp=%u 256-entry ramp synthesised\n", ++sRamps,
                         command.bitbltbuf.dbp);
        }
    }
    // TOL_WATCH_PAGE: name every upload that lands in a watched page, with the
    // shape that wrote it, so a later overwrite can be attributed by order.
    if (watch::active()) {
        GsPageSet watched;
        gsMarkPages(watched, command.bitbltbuf.dbp, std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                    command.bitbltbuf.dpsm, command.trxreg.rrw, command.trxreg.rrh,
                    command.trxpos.dsax, command.trxpos.dsay);
        char detail[192];
        std::snprintf(detail, sizeof(detail),
                      "dbp=%u dbw=%u dpsm=%u rrw=%u rrh=%u dsax=%u dsay=%u bytes=%u patched=%d",
                      command.bitbltbuf.dbp, command.bitbltbuf.dbw, command.bitbltbuf.dpsm,
                      command.trxreg.rrw, command.trxreg.rrh, command.trxpos.dsax, command.trxpos.dsay,
                      sizeBytes, m_impl->patchingHostWrite ? 1 : 0);
        watch::report("upload", watched, false, detail);
    }
    // TOL_DUMP_XFER=<dir>: save the first full payload of each transfer shape and
    // print a hash of it, so an upload's bytes can be diffed against the same
    // transfer decoded out of a PCSX2 .gs dump.
    static const char *const sDumpDir = tol::env::cstr("TOL_DUMP_XFER");
    if (const char *dumpDir = sDumpDir; dumpDir != nullptr && data && sizeBytes) {
        struct Acc {
            uint32_t dbp, dpsm, rrw, rrh;
            std::vector<uint8_t> bytes;
            uint64_t fnv;
            bool saved;
        };
        static Acc sAcc[16] = {};
        static uint32_t sAccCount = 0u;
        const uint32_t dbp = command.bitbltbuf.dbp, dpsm = command.bitbltbuf.dpsm;
        const uint32_t rrw = command.trxreg.rrw, rrh = command.trxreg.rrh;
        Acc *slot = nullptr;
        for (uint32_t i = 0u; i < sAccCount; ++i)
            if (sAcc[i].dbp == dbp && sAcc[i].dpsm == dpsm && sAcc[i].rrw == rrw && sAcc[i].rrh == rrh) {
                slot = &sAcc[i];
                break;
            }
        if (slot == nullptr && sAccCount < 16u) {
            slot = &sAcc[sAccCount++];
            slot->dbp = dbp;
            slot->dpsm = dpsm;
            slot->rrw = rrw;
            slot->rrh = rrh;
            slot->fnv = 1469598103934665603ull;
            slot->saved = false;
        }
        if (slot != nullptr && !slot->saved) {
            slot->bytes.insert(slot->bytes.end(), data, data + sizeBytes);
            for (uint32_t i = 0u; i < sizeBytes; ++i) {
                slot->fnv ^= data[i];
                slot->fnv *= 1099511628211ull;
            }
            const size_t want = static_cast<size_t>(rrw) * rrh * 4u;
            const auto state = m_impl->transfer->snapshot();
            if (state.copiedPixels >= state.totalPixels || slot->bytes.size() >= want) {
                slot->saved = true;
                uint32_t nz = 0u;
                for (uint8_t v : slot->bytes)
                    nz += v != 0u;
                std::fprintf(stderr,
                             "[xferdata] frame=%u dbp=%u dpsm=%u rrw=%u rrh=%u bytes=%zu nonzero=%u fnv=%016llX "
                             "patched=%d covered_open=%d\n",
                             watch::frameNumber(), dbp, dpsm, rrw, rrh, slot->bytes.size(), nz,
                             static_cast<unsigned long long>(slot->fnv),
                             m_impl->patchingHostWrite ? 1 : 0,
                             m_impl->coveredTransferOpen ? 1 : 0);
                char name[512];
                std::snprintf(name, sizeof(name), "%s/xfer_dbp%u_%ux%u.bin", dumpDir, dbp, rrw, rrh);
                if (std::FILE *fp = std::fopen(name, "wb")) {
                    std::fwrite(slot->bytes.data(), 1u, slot->bytes.size(), fp);
                    std::fclose(fp);
                    std::fprintf(stderr, "[xferdata] wrote %s\n", name);
                }
                // TOL_DUMP_VRAM_PATH also set: capture local memory at the moment the
                // payload has just been consumed, i.e. before any later draw reuses it.
                if (const char *vramPrefix = tol::env::cstr("TOL_DUMP_VRAM_PATH");
                    vramPrefix != nullptr && *vramPrefix != '\0') {
                    char vname[512];
                    std::snprintf(vname, sizeof(vname), "%s_xfer_dbp%u_%ux%u.bin", vramPrefix, dbp,
                                  rrw, rrh);
                    if (std::FILE *vf = std::fopen(vname, "wb")) {
                        std::fwrite(m_impl->vram.data(), 1u, m_impl->vram.size(), vf);
                        std::fclose(vf);
                        std::fprintf(stderr, "[xferdata] wrote %s\n", vname);
                    }
                }
            }
        }
    }
    if (m_impl->coveredTransferOpen) {
        const auto state = m_impl->transfer->snapshot();
        m_impl->coveredTransferOpen = state.direction == 0u && state.copiedPixels < state.totalPixels;
    }
    if (m_impl->patchingHostWrite) {
        Impl::ProfTimer pt(*m_impl, m_impl->profNanos, Impl::kProfChunkCopies);
        const auto after = m_impl->transfer->snapshot();
        if (after.copiedPixels > before.copiedPixels) {
            const bool fullTransfer = before.copiedPixels == 0u &&
                                      after.copiedPixels >= before.totalPixels;
            m_impl->targets->patchHostWrite(
                pages, fullTransfer ? covered : GsPageSet{}, command.bitbltbuf.dbp,
                std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                command.trxpos.dsax, command.trxpos.dsay, command.trxreg.rrw,
                before.copiedPixels, after.copiedPixels);
        }
        if (covered.any() && before.copiedPixels == 0u &&
            after.copiedPixels >= before.totalPixels)
            m_impl->targets->releaseOwnedPages(covered);
        m_impl->patchingHostWrite = false;
    }
}

void SdlGpuBackend::Flush() {
    Impl::ProfTimer profFlushCall(*m_impl, m_impl->profNanos, Impl::kProfFlushCall);
    std::lock_guard lock(m_impl->mutex);
    struct HoldProbe {
        const char *name;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~HoldProbe() {
            static const bool sEnabled = tol::env::present("TOL_GS_HOLD");
            if (!sEnabled)
                return;
            const double ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            if (ms >= 10.0)
                std::fprintf(stderr, "[gshold] %s %.1fms\n", name, ms);
        }
    } holdProbe{"Flush"};
    m_impl->flushDraws();
}

void SdlGpuBackend::TextureFlush() {
    // The texture cache is keyed on local-memory ranges and invalidated by the
    // transfers that write them, so an explicit TEXFLUSH has nothing to do.
    // In particular it must not drop the resolved-draw cache: games issue
    // TEXFLUSH between ordinary draws as a no-op hint, and invalidating here
    // sends every following primitive down the full resolve path.
}

void SdlGpuBackend::Sync(GSSyncReason reason) {
    const auto syncStart = std::chrono::steady_clock::now();
    struct SyncProf {
        Impl &impl;
        std::chrono::steady_clock::time_point start;
        ~SyncProf() {
            impl.profNanos[Impl::kProfSyncCall] += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start).count());
        }
    } syncProf{*m_impl, syncStart};
    std::lock_guard lock(m_impl->mutex);
    m_impl->invalidateSubmitCache();
    struct HoldProbe {
        const char *name;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~HoldProbe() {
            static const bool sEnabled = tol::env::present("TOL_GS_HOLD");
            if (!sEnabled)
                return;
            const double ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            if (ms >= 10.0)
                std::fprintf(stderr, "[gshold] %s %.1fms\n", name, ms);
        }
    } holdProbe{"Sync"};
    switch (reason) {
    case GSSyncReason::LocalToHost:
    case GSSyncReason::DebugReadback:
    case GSSyncReason::Reset:
        m_impl->settleAll();
        break;
    case GSSyncReason::Finish:
    case GSSyncReason::Presentation:
    default:
        m_impl->flushDraws();
        break;
    }
}

PresentationFrame SdlGpuBackend::Present(const GSPresentationRequest &request) {
    return DisplayPreparedPresentation(PreparePresentation(request));
}

GSPresentationTicket SdlGpuBackend::PreparePresentation(const GSPresentationRequest &request) {
    // TOL_PRESENT_RATE=1: where the present thread's wall time goes, so a slow start is measured, not guessed.
    const bool rateProbe = [] {
        static const bool enabled = tol::env::present("TOL_PRESENT_RATE");
        return enabled;
    }();
    const auto probeLease0 = std::chrono::steady_clock::now();
    auto prepared = m_impl->leasePresentation();
    const auto probeLease1 = std::chrono::steady_clock::now();
    prepared->sourceVsyncTick = request.vsyncTick;
    auto &slot = prepared->pool->slots[prepared->slot];
    Impl::PresentStage stage;
    std::chrono::steady_clock::time_point probeLock{};
    std::chrono::steady_clock::time_point probeBody{};
    std::chrono::steady_clock::time_point probeFinish{};
    {
        std::unique_lock<std::mutex> lock(m_impl->mutex);
        Impl::ProfTimer prof(*m_impl, m_impl->profNanos, Impl::kProfPreparePresent);
        probeLock = std::chrono::steady_clock::now();
        Impl::ScopedTimer timer(m_impl->backendNanos);
        m_impl->retirePresentationFences(slot);
        m_impl->preparingSlot = &slot;
        struct ClearPreparingSlot {
            Impl &impl;
            ~ClearPreparingSlot() { impl.preparingSlot = nullptr; }
        } clearPreparingSlot{*m_impl};
        m_impl->presentSource = slot.texture;
        m_impl->presentSourceWidth = slot.width;
        m_impl->presentSourceHeight = slot.height;
        // TOL_WATCH_PAGE: a frame boundary, printed only when a watched page was
        // written since the previous one.
        const uint32_t frame = ++watch::frameNumber();
        // TOL_TRACE_FRAME=1: one line per presented frame. Probes that cannot
        // stamp themselves (TOL_TRACE_CALL lives in the runtime) are ordered
        // against these markers, so a span can be counted in frames.
        static const bool sTraceFrame = tol::env::present("TOL_TRACE_FRAME");
        if (sTraceFrame)
            std::fprintf(stderr, "[frame] %u\n", frame);
        watch::frameBoundary(frame);
        m_impl->reportStats();
        m_impl->lastError.clear();
        m_impl->applyRequestedScale();
        // TOL_HOST_MOVIE: while the host decoder has a frame, present it instead of the guest GS image and skip
        // acquirePresentation() entirely - it flushes the guest's draw queue, so with a host movie on screen the
        // guest's VU1/GS work can no longer stall playback.
        uint32_t movieW = 0u;
        uint32_t movieH = 0u;
        std::vector<uint8_t> moviePixels;
        if (tol_host_movie::copyFrame(movieW, movieH, moviePixels))
        {
            stage.frame.pixels = std::move(moviePixels);
            stage.frame.width = movieW;
            stage.frame.height = movieH;
            stage.frame.rowPitchBytes = movieW * 4u;
            stage.frame.displayFbp = 0u;
            stage.frame.sourceFbp = 0u;
            stage.frame.usedPreferred = false;
            stage.frame.mode = GSPresentationMode::HostPixels;
            stage.haveFrame = true;
            stage.gsActive = false;
            stage.native = false;
            stage.download = false;
            stage.dualCircuit = false;
        }
        else
        {
            m_impl->acquirePresentation(request, stage);
        }
        probeBody = std::chrono::steady_clock::now();
        m_impl->finishPresentation(stage);
        probeFinish = std::chrono::steady_clock::now();
        if (!m_impl->lastError.empty())
            throw std::runtime_error(m_impl->lastError);
    }
    prepared->haveFrame = stage.haveFrame;
    prepared->gsActive = stage.gsActive;
    prepared->download = stage.download;
    prepared->frame = std::move(stage.frame);
    if (rateProbe)
    {
        static auto sLast = std::chrono::steady_clock::now();
        static uint32_t sCount = 0u, sLocked = 0u;
        static double sLeaseMs = 0.0, sLockMs = 0.0, sBodyMs = 0.0, sFinishMs = 0.0;
        const auto ms = [](auto a, auto b) {
            return std::chrono::duration<double, std::milli>(b - a).count();
        };
        ++sCount;
        const auto now = std::chrono::steady_clock::now();
        sLeaseMs += ms(probeLease0, probeLease1);
        sLockMs += ms(probeLease1, probeLock);
        sBodyMs += ms(probeLock, probeBody);
        sFinishMs += ms(probeBody, probeFinish);
        if (sLockMs + sBodyMs > 20.0)
            ++sLocked;
        const double secs = std::chrono::duration<double>(now - sLast).count();
        if (secs >= 1.0)
        {
            const double n = sCount > 0u ? static_cast<double>(sCount) : 1.0;
            const double dispN = gProbeDisplayCount > 0u ? static_cast<double>(gProbeDisplayCount) : 1.0;
            std::fprintf(stderr,
                         "[present] %.1f/s | avg lease=%.1fms lockwait=%.1fms body=%.1fms finish=%.1fms "
                         "display=%.1fms | slow=%u\n",
                         sCount / secs, sLeaseMs / n, sLockMs / n, sBodyMs / n, sFinishMs / n,
                         gProbeDisplayMs / dispN, sLocked);
            sLast = now;
            sCount = 0u;
            sLocked = 0u;
            sLeaseMs = sLockMs = sBodyMs = sFinishMs = 0.0;
            gProbeDisplayMs = 0.0;
            gProbeDisplayCount = 0u;
        }
    }
    return prepared;
}

PresentationFrame SdlGpuBackend::DisplayPreparedPresentation(const GSPresentationTicket &ticket) {
    Impl::ProfTimer prof(*m_impl, m_impl->profNanos, Impl::kProfDisplayPresent);
    const auto displayT0 = std::chrono::steady_clock::now();
    struct DisplayProbe {
        std::chrono::steady_clock::time_point start;
        ~DisplayProbe() {
            gProbeDisplayMs +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            ++gProbeDisplayCount;
        }
    } displayProbe{displayT0};
    const auto *prepared = dynamic_cast<const Impl::PreparedFrame *>(ticket.get());
    if (!prepared || prepared->pool != m_impl->presentationPool)
        throw std::invalid_argument("SDL GPU presentation ticket belongs to another backend");
    Impl::DisplayTimer timer(m_impl->displayNanos);
    {
        std::lock_guard lock(prepared->pool->mutex);
        if (prepared->pool->closing)
            throw std::runtime_error("SDL GPU presentation cancelled");
    }
    auto &slot = prepared->pool->slots[prepared->slot];
    if (prepared->haveFrame && m_impl->window != nullptr) {
        if (slot.prepared && !SDL_WaitForGPUFences(m_impl->device.handle(), true, &slot.prepared, 1))
            throw std::runtime_error(std::string("SDL_WaitForGPUFences(snapshot): ") + SDL_GetError());
        std::string error;
        if (!m_impl->showInWindow(&slot, error))
            throw std::runtime_error(error);
        m_impl->lastDisplayedSlot = prepared->slot;
        m_impl->lastGameFrame = m_impl->lastShown;
        m_impl->updatePerformanceTitle(prepared->gsActive);
    }
    PresentationFrame frame = prepared->frame;
    if (prepared->download) {
        std::string error;
        if (!m_impl->device.downloadTexture(slot.texture, slot.width, slot.height, frame.pixels, error))
            throw std::runtime_error(error);
    }
    if (prepared->haveFrame)
        m_impl->capturePresentedFrame(slot, prepared->sourceVsyncTick);
    return frame;
}

bool SdlGpuBackend::PresentHostMovie() {
    if (!tol_host_movie::hasFrame())
        return false;
    // A zeroed request is intentional: the movie frame replaces the guest frame, so no GS register state is
    // read and no guest draw work is flushed.
    GSPresentationRequest request{};
    auto ticket = PreparePresentation(request);
    DisplayPreparedPresentation(ticket);
    return true;
}

void SdlGpuBackend::CancelPreparedPresentations() noexcept {
    std::lock_guard lock(m_impl->presentationPool->mutex);
    m_impl->presentationPool->closing = true;
    m_impl->presentationPool->available.notify_all();
}

bool SdlGpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba) {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->device.valid() || !gsIsColorFramePsm(context.frame.psm))
        return false;
    if (!m_impl->flushDraws())
        return false;

    std::string error;
    GsSurface *surface = m_impl->targets->acquire(
        context.frame.fbp << 5u, context.frame.fbw, context.frame.psm, false,
        static_cast<uint32_t>(context.scissor.x1) + 1u,
        static_cast<uint32_t>(context.scissor.y1) + 1u, error);
    if (!surface || !m_impl->targets->prepareColorView(*surface, error)) {
        m_impl->setError(std::move(error));
        return false;
    }
    return m_impl->clearSurface(*surface,
                                static_cast<float>(rgba & 0xffu) / 255.0f,
                                static_cast<float>((rgba >> 8u) & 0xffu) / 255.0f,
                                static_cast<float>((rgba >> 16u) & 0xffu) / 255.0f,
                                static_cast<float>((rgba >> 24u) & 0xffu) / 255.0f);
}

uint32_t SdlGpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->transfer)
        return 0u;
    return m_impl->transfer->consumeLocalToHost(dst, maxBytes);
}

uint32_t SdlGpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw,
                                 uint32_t x, uint32_t y) const {
    std::lock_guard lock(m_impl->mutex);
    m_impl->invalidateSubmitCache();
    GsPageSet pages;
    gsMarkPages(pages, base, bw, psm, x + 1u, y + 1u);
    m_impl->settleFor(pages);
    return m_impl->vram.read(psm, base, bw, x, y);
}

void SdlGpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw,
                              uint32_t x, uint32_t y, uint32_t value) {
    std::lock_guard lock(m_impl->mutex);
    m_impl->invalidateSubmitCache();
    GsPageSet pages;
    gsMarkPages(pages, base, bw, psm, x + 1u, y + 1u);
    m_impl->settleFor(pages, true);
    m_impl->vram.write(psm, base, bw, x, y, value);
    m_impl->invalidatePages(pages);
    if (watch::active()) {
        char detail[160];
        std::snprintf(detail, sizeof(detail), "psm=%u base=%u bw=%u x=%u y=%u value=0x%08X",
                      psm, base, bw, x, y, value);
        watch::report("cpuwrite", pages, false, detail);
    }
}

void SdlGpuBackend::SnapshotVram(std::vector<uint8_t> &out) const {
    std::lock_guard lock(m_impl->mutex);
    m_impl->invalidateSubmitCache();
    m_impl->settleAll();
    out.assign(m_impl->vram.data(), m_impl->vram.data() + m_impl->vram.size());
}

GSTransferSnapshot SdlGpuBackend::GetTransferSnapshot() const {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->transfer)
        return {};
    return m_impl->transfer->snapshot();
}

void SdlGpuBackend::setCompletedRenderCounter(CompletedRenderCounter counter) {
    m_impl->completedRenderCounter = counter;
    m_impl->titleSampleStart = {};
    m_impl->titlePresents = m_impl->titleActiveFrames = 0u;
}

void SdlGpuBackend::setResolutionScale(uint32_t scale) {
    std::lock_guard lock(m_impl->mutex);
    m_impl->flushDraws();
    std::string error;
    if (m_impl->targets) {
        m_impl->targets->resolveAll(error);
        m_impl->targets->setScale(scale);
        m_impl->invalidateColorCache();
        m_impl->scale = m_impl->targets->scale();
    } else {
        m_impl->scale = std::clamp<uint32_t>(scale, 1u, 8u);
    }
    m_impl->activeScale.store(m_impl->scale, std::memory_order_release);
}

uint32_t SdlGpuBackend::resolutionScale() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->scale;
}

void SdlGpuBackend::requestResolutionScale(uint32_t scale) {
    m_impl->requestedScale.store(std::clamp<uint32_t>(scale, 1u, 8u), std::memory_order_release);
}

uint32_t SdlGpuBackend::activeResolutionScale() const {
    return m_impl->activeScale.load(std::memory_order_acquire);
}

void SdlGpuBackend::setGameWidescreenQuery(GameWidescreenQuery query) {
    m_impl->widescreenQuery = query;
}

int SdlGpuBackend::gameWidescreen() const {
    return m_impl->gameWidescreen();
}

void SdlGpuBackend::setOverlay(SdlGpuOverlay *overlay) {
    m_impl->overlay = overlay;
    m_impl->overlayCaptured = false;
}

void SdlGpuBackend::setDisplayOptions(const SdlGpuDisplayOptions &options) {
    m_impl->displayOptions = options;
    m_impl->removeLineBlend.store(options.removeLineBlend, std::memory_order_relaxed);
}

const SdlGpuDisplayOptions &SdlGpuBackend::displayOptions() const {
    return m_impl->displayOptions;
}

bool SdlGpuBackend::supportsPresentMode(SDL_GPUPresentMode mode) const {
    return m_impl->window &&
           SDL_WindowSupportsGPUPresentMode(m_impl->device.handle(), m_impl->window, mode);
}

SDL_Window *SdlGpuBackend::window() const {
    return m_impl->window;
}

SDL_GPUDevice *SdlGpuBackend::gpuDevice() const {
    return m_impl->device.handle();
}

SDL_GPUTextureFormat SdlGpuBackend::windowTextureFormat() const {
    return m_impl->window ? SDL_GetGPUSwapchainTextureFormat(m_impl->device.handle(), m_impl->window)
                          : SDL_GPU_TEXTUREFORMAT_INVALID;
}

SdlPadInput &SdlGpuBackend::padInput() {
    return m_impl->pad;
}

SdlGpuRect SdlGpuBackend::displayRect() const {
    return m_impl->lastRect;
}

void SdlGpuBackend::requestCapture(bool withOverlay, SdlGpuCaptureCallback done) {
    m_impl->captureRequests.push_back({withOverlay, std::move(done)});
}

bool SdlGpuBackend::openWindow(const char *title, uint32_t width, uint32_t height,
                               std::string &error) {
    std::lock_guard lock(m_impl->mutex);
    if (!m_impl->device.valid()) {
        error = "SDL GPU device is not available";
        return false;
    }
    if (m_impl->window != nullptr)
        return true;

    if (width == 0u || height == 0u) {
        // 16:9 (the mainstream widescreen shape), at the largest whole multiple of the GS height that leaves
        // room on the desktop.
        SDL_Rect usable{0, 0, 1280, 960};
        SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable);
        const uint32_t multiple = std::max<uint32_t>(
            1u, static_cast<uint32_t>(usable.h * 0.85 / 448.0));
        height = 448u * multiple;
        width = height * 16u / 9u;
    }
    // High pixel density: on a scaled desktop the swapchain is then as many
    // pixels as the window covers, rather than its logical size stretched by
    // the compositor, which would shrink a high internal resolution and blur
    // what is left.
    m_impl->window = SDL_CreateWindow(title, static_cast<int>(width), static_cast<int>(height),
                                      SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!m_impl->window) {
        error = std::string("SDL_CreateWindow: ") + SDL_GetError();
        return false;
    }
    setWindowIcon(m_impl->window);
    if (!SDL_ClaimWindowForGPUDevice(m_impl->device.handle(), m_impl->window)) {
        error = std::string("SDL_ClaimWindowForGPUDevice: ") + SDL_GetError();
        SDL_DestroyWindow(m_impl->window);
        m_impl->window = nullptr;
        return false;
    }
    SDL_ShowWindow(m_impl->window);
    SDL_RaiseWindow(m_impl->window);
    std::string inputError;
    if (!m_impl->pad.initialize(inputError))
        std::fprintf(stderr, "[pad] %s; keyboard remains available\n", inputError.c_str());
    return true;
}

bool SdlGpuBackend::hasWindow() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->window != nullptr;
}

// Window thread only, like everything the window and pad touch, so neither
// takes the backend lock: the overlay calls back into the backend from here.
bool SdlGpuBackend::pumpEvents() {
    if (!m_impl->window)
        return true;
    return m_impl->pumpEvents();
}

void SdlGpuBackend::hostPadState(uint32_t &held, uint32_t &pressed, uint32_t &sticks) const {
    m_impl->pad.read(held, pressed, sticks);
}

bool SdlGpuBackend::deviceReady() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->device.valid();
}

std::string SdlGpuBackend::driverName() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->device.driverName();
}

std::string SdlGpuBackend::videoDriverName() const {
    const char *driver = SDL_GetCurrentVideoDriver();
    return driver != nullptr ? driver : "none";
}

std::string SdlGpuBackend::lastError() const {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->lastError;
}

SdlGpuStats SdlGpuBackend::stats() const {
    std::lock_guard lock(m_impl->mutex);
    SdlGpuStats result = m_impl->stats;
    if (m_impl->targets) {
        const GsTargetCacheStats &cache = m_impl->targets->stats();
        result.colorResolves = cache.colorResolves;
        result.colorRefreshes = cache.colorRefreshes;
        result.resolvedPixels = cache.resolvedPixels;
        result.refreshedPixels = cache.refreshedPixels;
        result.surfacesCreated = cache.surfacesCreated;
    }
    if (m_impl->textures) {
        const GsTextureCacheStats &cache = m_impl->textures->stats();
        result.textureLookups = cache.lookups;
        result.textureHits = cache.hits;
        result.textureBuilds = cache.builds;
        result.textureInvalidations = cache.invalidations;
        result.textureEvictions = cache.evictions;
        result.texelsExpanded = cache.texelsExpanded;
        result.texturesFromRenderTargets = cache.renderTargetSources;
    }
    result.pipelinesCreated = m_impl->device.pipelineCount();
    return result;
}

void SdlGpuBackend::resetStats() {
    std::lock_guard lock(m_impl->mutex);
    m_impl->stats = {};
    if (m_impl->targets)
        m_impl->targets->resetStats();
    if (m_impl->textures)
        m_impl->textures->resetStats();
}

std::unique_ptr<SdlGpuBackend> createSdlGpuBackend(std::string &error) {
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        error = std::string("SDL_InitSubSystem(video): ") + SDL_GetError();
        return nullptr;
    }
    auto backend = std::make_unique<SdlGpuBackend>();
    if (!backend->m_impl->device.create(error))
        return nullptr;
    if (!backend->m_impl->createDummyTexture()) {
        error = backend->m_impl->lastError;
        return nullptr;
    }
    backend->m_impl->targets = std::make_unique<GsTargetCache>(
        backend->m_impl->device, backend->m_impl->vram);
    backend->m_impl->textures = std::make_unique<GsTextureCache>(
        backend->m_impl->device, backend->m_impl->vram, *backend->m_impl->targets);
    return backend;
}

} // namespace tol::gfx

