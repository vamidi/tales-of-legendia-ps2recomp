# Tales of the Abyss (Rebirth PC) — rendering notes for Tales of Legendia

Source reviewed: `D:\Personal\C++\tales-of-the-abyss-rebirth-pc`, v1.0.0, commit `fa531f5`
(2026-12-30). Paths below are relative to that project unless noted.

This is a transfer-oriented summary of everything rendering-related in that port: architecture,
exactness rules, performance techniques, tools, defaults, bugs and lessons, and how they map to
Legendia's current SDL3 GPU backend.

Deep dives in the Abyss repo (authoritative, read on demand):
- `docs/findings/011-native-renderer.md` — native renderer design, exact mode, targets, GPU memory,
  present, warp/FXAA/anisotropy, coverage numbers (the big one).
- `docs/findings/006-vu1-renderer.md` — field/skinned VU1 microcode and native CPU routines.
- `docs/findings/016-vu1-gpu.md` — VU1 as GPU compute shader; why it is a verifier, not a speedup.
- `docs/findings/021-high-fps.md` — 120/144/240 via in-between frames (GIF rewrite + GPU warp).
- `docs/findings/010-fmv-native.md` — native Sofdec player (libmpeg2, ADX, audio clock).
- `docs/findings/023-magic-lens-glitch.md` — open battle-background streak investigation.
- `docs/findings/007-maps.md`, `018-ee-thread-cost.md`, `019-ee-loop-cycle-charge.md` — map/warp and
  EE/VU thread cost context.
- `src/render/`, `runtime/ps2xRuntime/include/runtime/gs/`, `src/main.cpp` — source and defaults.

---

## 1. Renderer options and selection

| Backend | Description |
|---|---|
| `native-vk` | Port's own Vulkan 1.3 renderer. **Default since v1.0.0** (`renderer-default-1128`). Requires dynamic rendering, dual-source blending; exact mode uses fragment shader interlock / ROVs. Own thin device layer + VMA, own loader. |
| `native-dx12` | Own D3D12 backend on the same interface/shaders. Works, but **frozen/experimental** — newer features are Vulkan-only. |
| `pcsx2` | PCSX2 GS DLL (`pcsx2gs.dll` / `libpcsx2gs.so`) taking the raw GIF stream. Windows fallback when Vulkan is unusable. |
| `builtin` (`nativo`) | Port's CPU GS (`GSCpuBackend` + `gs_cpu_raster.cpp`). Also the **reference** for pixel tests, save-state/VRAM authority and fallback. A legacy OpenGL GPU GS also exists in `runtime/ps2xRuntime/src/lib/gs/gpu/`. |

Selection in `src/main.cpp` (~lines 424–480): `native-vk` is probed at startup with the renderer's own
`vulkanDeviceUsable()`; on failure it falls back to PCSX2 GS on Windows, built-in GS elsewhere.

Window/input/menus: SDL3 + Dear ImGui. Native presents through its own Vulkan swapchain in the SDL3
window (`native_present.cpp`); raylib/OpenGL is only a fallback path.

Runtime structure (`runtime/ps2xRuntime`):
- `include/runtime/gs/` — interfaces: `gs_backend.h` (`GSRasterBackend`), `gs_frontend.h` (`GS`),
  `gs_threaded_backend.h`, `gs_cpu_backend.h`, `gs_pcsx2_backend.h`, `gs_gpu_backend.h`,
  `gs_levelb.h`, `gs_recording.h`, `gs_flip_hold.h`, `gs_present_pace.h`, `gs_aspect.h`,
  `gs_live_backend.h`, `gs_state_padding.h`.
- `src/lib/gs/` — `gs_frontend.cpp` (~178 KB), `gs_threaded_backend.cpp`, `gs_cpu_backend.cpp`,
  `gs_cpu_raster.cpp`, `gs_pcsx2_backend.cpp`, `gs_recording.cpp`, `gs_swizzle.cpp`,
  `ps2_gs_memory.cpp`, `ps2_gif_arbiter.cpp`, `gpu/` (legacy OpenGL GS).
- `src/lib/vu/` — `ps2_vu1_core.cpp`, `ps2_vu1_impl.inl`; runtime VU1 interpreter/recompiled runner.
- `src/lib/ps2_path3_fifo.h`, `ps2_vif1_interpreter.cpp`, `ps2_memory.cpp`, `ps2_save_state.cpp` —
  PATH3 masked FIFO fix (see §9).

GS front end (`gs_frontend.cpp`): parses GIF packets into primitives, applies register writes,
transfers/CLUT loads, vsyncs, display register snapshots (with in-band write ordering), debug
history (`GSDebugHistoryEntry`), isolated inner GS objects (used by the frame-rate wrapper), and
raw-GIF pass-through for PCSX2/wrapper backends.

---

## 2. Native renderer architecture (`src/render/`)

### 2.1 Device layer (`render_device.h`)

Small graphics abstraction sized to the renderer: textures (with mip levels), two targets
(colour + depth), pipelines from a compact `PipelineKey` (blend factors/op, colour mask, depth
test/write, exact, VU1, own-pixel, shadow, add, lean, cull, cut), push/root constants, vertex ring
(`beginVertices`/`endVertices`), draws, compute pipelines/storage buffers/dispatches, readback,
target write/copy, GS-memory compute ops, present/merge/overlay, optional capability flags
(`exactSupported`, `shadowSupported`, `addBlendSupported`, `gsMemorySupported`,
`depthMaskSupported`, `mergeSupported`, `warpSupported`, `copySamplerTaps`, …).

Backends:
- `src/render/vk/vk_device.cpp` (~464 KB) — Vulkan 1.3, dynamic rendering, dual-source blending,
  VMA, runtime loader, GPU timestamps, render-thread support, present-merge/warp/FXAA/sharp/movie
  upscale, validation via `PS2X_NATIVE_VALIDATION`.
- `src/render/d3d12/d3d12_device.cpp` (~147 KB) — D3D12, ROVs, D3D12MA, WARP fallback, same shaders.
- `src/render/render_thread.cpp` — optional render thread replaying the GS worker's calls
  (`PS2X_NATIVE_RENDER_THREAD=1`); GS worker only waits at readbacks/GPU answers or after
  `PS2X_NATIVE_RENDER_AHEAD` fields.
- `src/render/native_present.cpp` — own SDL3 window present, fit rect, vsync, overlay mailbox,
  FPS/panel drawing.

Shaders are **HLSL only**, compiled by DXC at build time to SPIR-V (Vulkan) and DXIL (D3D12)
(`src/render/CMakeLists.txt`). macOS uses prebuilt SPIR-V headers (`TOA_RENDER_PREBUILT_SHADERS`);
missing headers compile the corresponding feature out with a log line.

### 2.2 Level A — GS primitives (`gs_renderer.cpp/.h`)

`GSRenderer` draws decoded `GSPrimitiveBatch`es with GS semantics:
- XYOFFSET, scissor at output scale, ZTE/ZTST/ZMSK, FBMSK by channel, COLCLAMP, FBA, fog,
  TFX/TCC, CLUT (CLD 0–7, CSM1/CSM2, CSA), REGION_CLAMP/REGION_REPEAT, texel filtering in-shader
  with `Load` (exact GS sampling), all PSMs (CT32/24/16/16S, T8/T4/T8H/T4HL/T4HH, Z formats),
  lines/points (`PS2X_NATIVE_LINES`), clears, transfers, CLUT loads, VRAM writes.
- **Fixed-function mode**: dual-source blending with the GS floor emulated, depth test, AFAIL by
  an inverted second pass.
- **Exact mode** (`ps_exact`, default where GPU supports interlock/ROVs): integer GS pixel ops on
  R32U targets — alpha test with every AFAIL, DATE, Z test/write, `((A-B)*C>>7)+D`, PABE,
  COLCLAMP, FBA, FBMSK per bit, 24-bit frame buffers — ordered per pixel by fragment shader
  interlock (Vulkan rasterizer-ordered views) or ROVs (D3D12).
- `GSMemory` (`gs_memory.cpp/.h`) — CPU copy of 4 MB GS VRAM + CLUT buffer, texture decoding and
  encoding, swizzle tables (`runtime/gs/ps2_gs_psmt4.h`, `psmt8`, `psmct32`, `psmct16`).

Exactness lessons (all from real bugs):
- Vulkan exact mode produced blocks of wrong pixels on NVIDIA: rasterizer-ordered targets needed
  `globallycoherent`/`Coherent` in SPIR-V (interlock orders but does not make stores visible).
- DXC emitted `OpEndInvocationInterlockEXT` before `OpBeginInvocationInterlockEXT` on the KEEP
  early-return path. Fix: `ps_exact` has one uniform path; both targets are read once and written
  once (own value where GS writes nothing), so every invocation begins and ends the interlock once.
- Vulkan validation flagged `OpDemoteToHelperInvocation`; enable `shaderDemoteToHelperInvocation`.
- `PS2X_NATIVE_GS_ROUNDING` (default on, Vulkan): matches PCSX2 software GS rounding — bilinear
  takes a 4-bit fraction and floors each step, MODULATE keeps Gouraud to 1/128, one fog floor.
  `PS2X_NATIVE_SW_ROUNDING=1` matches the port's CPU GS truncation (interpolated colour only).
- Validation: Vulkan validation + synchronization validation (`PS2X_NATIVE_VALIDATION=1` or
  `render_proto --debug`), plus `PS2X_NATIVE_REFERENCE=shadow` for CPU-GS vs renderer comparisons.

### 2.3 GPU-authoritative GS memory and target tracking

- **Targets** keyed by `(base, width, format, depth?)` at output scale; each 8 KB GS page belongs
  to at most one target. Dirty pages sync back before anything reads GS memory (texture, CLUT,
  transfer source, another target on the same pages). Page-granular syncs: whole-target syncs cost
  1,121 readbacks / 0.8 s per field in the garden; page-granular cost 42 / 8 ms.
- Writes through GS memory refresh/mark stale pages instead of dropping targets; targets can grow
  to the draw's scissor height at once; draws into page-aligned sub-rects use **views** inside a
  larger target (`findView`); targets are made at 1x and scaled on GPU.
- **GPU copy of GS memory** (`gs_memory.hlsl`): 4 MB VRAM storage buffer + palette; compute passes
  `cs_decode` (texture decode bit-exact to CPU), `cs_store` (exact target centre samples → VRAM),
  `cs_load` (VRAM → exact target), `gs_memory_merge.hlsl` (masked CPU writes merged into GPU-newer
  pages, `PS2X_NATIVE_MASKED_WRITE`, on by default). `PS2X_NATIVE_GPU_MEMORY=0` keeps memory on CPU.
- **Target → texture on GPU** (`gs_texels.hlsl`): texture reading drawn target pages is built by a
  compute copy/conversion (TEXA included), no readback; `-D TEXELS_MEAN` variant for mean of 2x2
  centre samples at even scales. Textures are **filled in place** when pages change (not
  recreated); keyed by registers/palette/page write counts; dropped after 120 unused fields or
  when their target goes; 256 MB cap with LRU eviction. `PS2X_NATIVE_GPU_TEXTURES=0` for A/B.
- **Feedback / self-target draws**: detected by page intersection with the draw's scissor; one
  batch at a time only when needed; `ownPixel` shader path when the texel is the pixel written;
  `PS2X_NATIVE_FEEDBACK_SOURCE` (default on) keeps the own colour target as the 3x source for the
  brighten pass when another target is dirty underneath; `PS2X_NATIVE_FEEDBACK_RUNS=0` reverts.
- **Batching**: `PS2X_NATIVE_SCOPE_DEFER` (default) records draws into a scope and emits in bulk;
  consecutive same-state batches merge; `PS2X_NATIVE_SUBMIT_CHUNK_MS` + submit adaptation when the
  GS thread is nearly full at 60 ticks; `PS2X_NATIVE_VERTEX_DIRECT`/`VERTEX_SPAN`; pipelines,
  descriptors, scissor and vertex buffers bound only when changed; `PS2X_NATIVE_DECODE_AHEAD`
  (default on) pre-decodes textures before the draw.
- **Fast paths**: `FAST_UPLOAD`/`UPLOAD_SPAN`/`UPLOAD_BLOCKS` for host→local transfers;
  `CLUT_PAGES`/`PALETTE_CACHE` avoid re-reading unchanged CLUT pages; `FAST_CLEAR` replaces the
  game's clearing strips with a target clear; `SKIP_OUTSIDE` skips sprites wholly outside scissor;
  `OWN_PIXEL`; `Z_JOIN`; `ADD_EARLY`/`ADD_BOX`; `HEIGHT_HINTS`.
- **Depth mask** (`gs_depth_mask.h`, default on): the depth-of-field mask is 7,168 sprites reading
  Z16S as PSMT8 through a 256-entry CLUT into framebuffer alpha. The renderer recognises the fixed
  tile sequence and replaces it with **one compute step + one sprite**.
- **Add boxes** (`gs_add_boxes.h`, default on): ~300 large rotated additive haze quads; CPU
  computes a conservative scissor box from a colour×alpha table, drawing the same triangle with a
  tight scissor (identical pixels, fewer fragments).

Measured garden frame: 30,325 GS primitives; 22,292 triangles from 1,038 VU1 runs of 6 programs;
~675 merged draws; 61 uploads (~1.2 MB) per frame; steps 4–5 of the frame are a depth-of-field blur
using depth-as-texture and two downsampled buffers. Exact mode at 1x: 46.09 dB vs CPU GS (62.77 dB
with CPU-GS rounding matched). Coverage sweep: 614 maps, 990 formations, 0 crashes, no open
native-only bug (at the time of writing).

---

## 3. Level B — drawing from VU1 input (`gs_levelb.h`, `src/render/vu1/`)

- A known VU1 `MSCAL` program+entry is drawn by `vs_vu1` directly from a copy of VU1 memory
  (batch, matrix, light list, GIF template, constants), skipping the VU1 run and its GIF packets.
  Kinds: field, skinned, two-pass (`4598`), scrolling UV (`dfcc`), field drawn twice (`lb581`).
- Positions/colour/fog/clip are computed in integer bit-exact float emulation (`vu1_position.hlsli`,
  `vu1_clip.hlsli`) so vertices match the microcode to 1/16 pixel; triangles crossing the near
  plane use the program's own guard-band clipper (`vs_vu1_cut`).
- Consecutive runs with same state/kind are merged into instanced draws.
- Defaults: on above 60 fps; auto-enabled at 60 with field60 where the GPU has room and in fights
  (`PS2X_LEVELB`, `PS2X_LEVELB_AT60`, `PS2X_LEVELB_FIGHT`); disabled when a test output needs every
  VU1 run (`gs_levelb.h` `needsEveryRun()`: GS recording, GIF capture, CPU comparison).
- **VU1 as GPU compute shader** (`src/render/vu1/vu1_core.hlsli` etc.): full exact VU1 interpreter
  in compute (softfloat matching SSE round-to-zero/FTZ/DAZ, flags/FIFO/FDIV/EFU/XGKICK/branches),
  bit-identical to compiled code across millions of runs. It is **not faster** overall (one thread
  per run is the wrong shape) — used as a **verifier** (`PS2X_VU1_GPU=verify`) and for the one
  proven kernel: skinned vertex loop as per-vertex kernel (faster than CPU on D3D12: 6.8 vs 12.1 ms
  in garden).

---

## 4. VU1 CPU side and runtime fixes

- `src/vu1_native.cpp`: native versions of hot VU1 routines — strip+clip, clip-to-buffer, lighting,
  strip pre-pass, skinning, projected strip, clipper pre-pass, vertex unpack, etc. Verified
  bit-for-bit against compiled code; SSE + AVX2 paths (AVX2 on by default where supported);
  preserve VU cycle counts, flag latency, DIV-in-flight behavior, MAC/status where needed.
- `vu1_recomp` composes compiled images as **variants**: an image differing only in trailing
  leftovers runs the closest compiled image block by block instead of falling back to the
  interpreter (`PS2X_VU1_RECOMP_SKIP`, `PS2X_VU1_VARIANT_VERIFY`).
- Runtime fixes from finding 006/016:
  - VU1 runs set FTZ/DAZ in MXCSR (`runLoopWith` in `ps2_vu1_core.cpp`); compiled fast FMACs
    assumed SSE flush-to-zero/denormals-are-zero.
  - Loaded qwords must be normalized again (`VU1_RECOMP_RAW_LOADS=1` restores old behavior);
    otherwise `MINIi` on exponent-255/denormal patterns made a character vanish.
  - NaN payloads depend on operand order; verifiers treat two NaN patterns as equal.
  - PATH3 masked FIFO fix: `ps2_path3_fifo.h` splits the masked chain by GIF packet and releases
    **one packet per MSKPATH3 1→0 window**, ahead of the next masked chain / on VIF1 reset / on
    unmasked PATH3; fast paths refuse while FIFO non-empty. Fixed title-screen speckles.

Tools (`tools/`): `vu_programs.py` (find VIF MPG uploads in ELF → 16 KB images), `vu1_scan.py`
(same from extracted disc files), `vudis.py` (disassemble/follow VU microcode), plus
`render-native/` local tools (`vu1_dump`, `frame_dump.py`, `catalog.py`, `gifdec.py`, `gsrec.py`,
`vu1_layout.py`).

---

## 5. Frame rate: 60 everywhere, then in-between frames

- **`field60.cpp`** (default on, load-guarded): the game stores `n = vblanks per game frame - 1`
  (`g_Sys+0x68`); towns/dungeons/world map use `n=1` (30 fps), battles/menus `n=0`. The wrapper
  turns `n=1` into `0` in the timing function for modes 6 (field) and 9 (world map), puts the two
  derived frame counts at their `n=0` values, and halves per-call NPC movers for allow-listed
  actor classes (`PS2X_FIELD_60_HALVE`). Load guard: if >10% of frames in a 60-frame window exceed
  ~20.8 ms, fall back to 30 for 15 s (doubling on repeat). No delta-time rewrite.
- **In-between frames** (`interp/gif_interp.cpp`, `gs_native_frame_rate.cpp`, finding 021):
  - Approach A: sits on the raw GIF stream, splits frames by DISPFB, matches primitives between
    frames by draw state + ST/Q, interpolates XYZ/ST/Q/RGBA/UV/FOG, replays each in-between pass
    with A+D restoration of registers written in the frame. Works on the PCSX2 GS path and the
    native path (the wrapper feeds passes through an isolated inner GS front end).
  - Native warp (`gs_warp.hlsl`, `PS2X_FRAME_RATE_WARP`): image-based interpolation from two
    merged real pictures — luma/fade analysis, coarse+refined block flow, warp/filter passes.
  - Clock-driven `t` grid; 4 ms match budget; adaptive bypass to 60 when cost/matching/EE wait
    demands; holds end as soon as the game thread waits for the GS thread.
- **Present pacing / flips**: `gs_present_pace.h`, `gs_flip_hold.h` (early flips held; display
  registers travel in-band via `PS2X_GS_FLIP_INBAND`), `PS2X_NATIVE_PRESENT_AT_VSYNC` for lower
  present latency, direct CRTC merge (`gs_present_direct.h`), submit adaptation.

---

## 6. Widescreen (`src/widescreen.h`, `src/wide_rooms.h`)

- Hook RenderWare's `RwCameraSetViewWindow` (per-frame camera setup): widen `x` by
  `k = aspect/(4/3)` on allow-listed call sites; frustum/culling widen automatically; present
  stretches to fill. Modes: off, 16:9, 21:9, 43:18, 32:9.
- EE consumers of camera screen position (battle screen-x, talk anchors) get a 4:3 shadow of the
  view matrix; `RwV3dTransformPoint` wrapped so gameplay still sees 4:3 coordinates.
- 2D HUD/text/balloons via Im2D: squeeze x around screen centre by `1/k` at draw time; restore
  vertices after. Full-screen fades/bars/copies (x span ≥95% width) untouched.
- Skits: fit their 640×480 page to the 4:3 window, widen full-width shapes, move portraits to the
  edge.
- **Wide rooms** (`wide_rooms.h`): rooms whose scenery outside windows is part of the room model
  get black walls generated from a per-map convex outline table, drawn into room picture + depth
  so scenery behind fails depth; only when wide. 257 room maps searched, 35 in table.

---

## 7. Visual enhancements and asset pipeline

**Textures**
- `gs_tex_upscale.*`: xBRZ 2x, Hybrid2 (xBRZ on flat/clean, bilinear on fine noise), ESRGAN;
  worker thread, content-hash cache, alpha weighting, mip levels (`PS2X_NATIVE_AF_COPY`).
- `gs_tex_esrgan.*`: Real-ESRGAN **SRVGGNetCompact (realesr-animevideov3)** weights, 4x via Vulkan
  compute on its own device/worker queue, area-downscaled to chosen scale; disk pack cache
  (`gs_tex_cache.h`); GPU budget per presented frame (`tex_pace_rate.h`).
- `gs_tex_pack.*` + `gs_tex_pack_key.h`: **PCSX2-format texture packs** on the native renderer with
  PCSX2-compatible names/hashes (XXH3-64 over GS blocks/expanded texels/CLUT, bits field,
  region), DDS BC1/BC2/BC3/BC7 + PNG loader, async worker, integer-scale resample, RAM-capped LRU.
- `gs_tex_disc.*`: decodes every texture on the disc (RenderWare PS2 texture natives, TIM2, inside
  CVM LZSS/AFS) — used by `--prebake-textures` (`gs_tex_prebake.h`), pinned tier 1 (skits,
  characters, events, fields), evictable tier 2 (battles, common archive).
- Content-based special cases (`gs_tex_content.h`, `gs_tex_share.h`, `gs_tex_title.h`,
  `gs_tex_world.*`, `gs_tex_world_soft.*`): title logo/library, world-map ground, portraits, menu
  photos, soft edges — border padding for repeating textures, colour restoration, detail boost,
  sharp-entry preloading.

**HD UI / fonts / shadows**
- `gs_hd_font.*`: battle/menu/results glyphs, words, frames, plates redrawn from closed curves at
  the game's places/widths/colours, per-size pictures, content-hash recognition, worker-built
  (`gs_hd_font_data.inc`).
- `gs_hd_icons.*`: vector HD button icons with analytic AA using the game's own CLUT entries.
- `gs_shadow.*` + `gs_shadow.hlsl`: replaces the round character blot with a character-shaped
  shadow — draws the character from the light into a mask atlas cell, then darkens the ground
  through per-pixel depth; geometry-only header with unit tests.
- `gs_map_corner.*`: world-map compass/ring/arrow/view cone/dots/height gauge redrawn from shapes.
- `gs_depth_mask.h`: depth-of-field mask pass as one compute step (see §2.3).

**Post / present / display**
- GPU **CRTC merge** (`gs_present.hlsl`): PMODE MMOD/ALP/SLBG, BGCOLOR, CT24/CT16, DISPLAY offsets,
  MAGH/MAGV, both read circuits, integer-identical to CPU compose; no readback. Direct fast path
  (`gs_present_direct.h`).
- `PS2X_NATIVE_PRESENT_SHARP`: Lanczos-3 separable resample when shrinking to window fit;
  `present_sharp_path.h` chooses passes (half-path for mixed shrink/magnify).
- `PS2X_NATIVE_FXAA` (default on): custom edge-directed pass; leaves flat areas, 3+ step ramps and
  >1 px steps alone; walks stairs up to 12 px; preserves UI via `fxaaKeepUi`/cells.
- `PS2X_NATIVE_TITLE_SMOOTH` (default on): removes colour steps in the dark title-screen wall.
- `PS2X_NATIVE_ANISOTROPY` 2/4/8/16: extra bilinear taps along footprint long axis, alpha-weighted;
  can sample upscaled copy mips (`PS2X_NATIVE_AF_COPY`).
- `PS2X_NATIVE_HD_TEXT` / `PS2X_NATIVE_TEX_FILTER=cubic`: sharper text edges, bicubic magnification.
- `PS2X_NATIVE_BLOOM_1X`: bloom chain passes read the 1x texture so halo width matches 1x at higher
  scales; mean-of-2x2 centre samples at even scales (`gs_texels.hlsl -D TEXELS_MEAN`).
- `PS2X_NATIVE_SPRITE_COVER`: above 1x, sprites/axis-aligned quads draw all subpixels of 1x pixels
  the GS covers (fixes dark first row/column and tile seams).
- `PS2X_MOVIE_UPSCALE`: **Anime4K mode A** (Clamp_Highlights → Restore_CNN_M → Upscale_CNN_x2_M)
  for Sofdec movies only, GPU-time budget fallback.
- **Native FMV** (`src/fmv/`, finding 010): libmpeg2 + own Sofdec demuxer/ADX decoder/player with
  4-frame ring and audio-clock sync; bypasses CRI player and emulated IPU (`TOA_FMV=ipu` fallback).

---

## 8. Tools, testing and diagnostics

- `render_proto` (`src/render/tools/render_proto.cpp`): headless replay of a GS recording between
  checkpoints; compares with CPU GS; exact/fixed modes, level B, texture dump, PSNR/Z JSON.
- GS recording (`PS2X_GS_RECORD`, `PS2X_GS_RECORD_CHECKPOINTS`, `gs_recording.*`): every backend
  op + VRAM/state checkpoints; replayed by `native_replay`, `render_proto`, tests.
- VU1 tracing/capture: `PS2X_VU1_TRACE`, `PS2X_VU1_CAPTURE`, `PS2X_VU1_STATS`,
  `PS2X_VU1_NATIVE_VERIFY`, `PS2X_VU1_VERIFY`; tools `vu1_dump`, `vu1_replay`, `vu1_gpu_check`,
  `vu1_layout.py`, `catalog.py`, `frame_dump.py`, `gifdec.py`, `gsrec.py`.
- `tools/vu_programs.py`, `vu1_scan.py`, `vudis.py`; `tools/gen_local.py` (local-context EE native
  routines from recompiled functions).
- Headless GPU tests on Linux via Mesa `lavapipe`; PSNR against PCSX2 software renderer and CPU GS;
  `PS2X_NATIVE_DRAW_TRACE`, `PS2X_NATIVE_FRAME_TIMING`, `PS2X_NATIVE_WAIT_STATS`,
  `PS2X_NATIVE_DEBUG`, `PS2X_NATIVE_VRAM_LOG`; shadow comparison (`PS2X_NATIVE_REFERENCE=shadow`);
  failure injection (`PS2X_NATIVE_FAIL_AT`); deterministic fingerprints.
- Large set of narrow `PS2X_NATIVE_*` env knobs used for A/B and regression gates.

Default-on native features (v1.0.0): present sharp, sprite cover (scale >1), bloom 1x (scale >1),
HD icons, HD font, FXAA, shadows, depth mask, add early/add box, GPU memory mirror, masked writes,
GS rounding, fast upload/upload blocks, decode ahead, skip outside, own pixel, fast clear,
feedback source, level B above 60 / field60 with GPU room, field60.

---

## 9. Bugs and gotchas worth remembering

1. **PATH3 masked FIFO** — title speckles; release one GIF packet per MSKPATH3 window (§4).
2. **VU1 raw loads/NaN/denormals** — normalize loads; set FTZ/DAZ in MXCSR; NaN payloads differ by
   operand order; keep cycle/flag/DIV latency exact in native routines (§4).
3. **Interlock coherence and control flow** — `Coherent` targets on SPIR-V; single uniform path so
   every invocation begins and ends the interlock exactly once (§2.2).
4. **Target churn** — transfers dropping targets, 32-row growth, Z buffer used at two widths; fixed
   by refresh, views, grow-to-scissor, 1x targets scaled on GPU.
5. **Whole-target syncs** — 1,000+ readbacks/field; page-granular syncs fixed it.
6. **Texture cache leaks** — keying by page write counts kept 30k+ textures and caused device-lost
   on 4 GB GPU; fill in place + drop on change + LRU cap fixed it.
7. **Feedback pass read at 1x / bloom halo at high scale** — fixed by `PS2X_NATIVE_FEEDBACK_SOURCE`
   and `PS2X_NATIVE_BLOOM_1X` (see finding 011 decisions).
8. **Sprite S/T/Q interpolation** — GS interpolates S/Q and T/Q linearly between mixed corners, not
   per-vertex S,T,Q.
9. **Primitive row end** — a primitive ending at row y was treated as reaching row y, making
   448-row FBs into 480-row targets overlapping Z/other FB pages; GS samples at integer positions
   (rows below `ceil(y)`).
10. **Blending/rounding** — `As` can be up to 2.0 while stored alpha is 0–0x80; fixed-function
    dual-source clamps; exact math needs ROV/interlock; matching PCSX2 software needs its floors.
11. **Per-primitive passes** — draws reading their own target became one pass per primitive;
    page-intersection scoping cut garden from 7,934 to 1,097 draws.
12. **Magic Lens glitch** (finding 023) — battle background horizontal streaks with Magic Lens
    open; likely authentic game behaviour; open pending PCSX2-ref check; lists DX11-vs-Vulkan
    PCSX2 GS differences (AutoFlush, barriers, prefer_new_textures, point/line expand, etc.).
13. **macOS** — new shader variants need refreshed prebuilt SPIR-V headers or the feature is
    compiled out with a log line.

---

## 10. Mapping to Tales of Legendia

Current Legendia state (from `PS2_PROJECT_STATE.md`, sessions 227–230): `sdlgpu` backend on
SDL3 GPU (Vulkan here); storm scene ~3–9 fps with ~3.1k render passes/frame, ~4.7k draws/frame,
DATE snapshot copies (~692/frame, +692 passes), deferred indexed expansions (~336/frame), alias
page copies (~4,376/frame), GPU idle waits, ~40% wall in guest/front-end submission. Title is
~60 fps; VU1 interpreter was ~38% of GameThread before VU1 AOT.

Priorities, highest value first:

1. **SDL_GPU's limitation is the root cause of your DATE/feedback workarounds.** Abyss evaluated
   SDL_GPU and rejected it for GS-exact rendering: no SRC1 blend factors (no dual-source blending),
   no fragment shader interlock/ROVs, no reading the framebuffer being drawn. Short term keep
   SDL_GPU and copy their algorithmic fixes; long term a small own-Vulkan backend (or a second
   backend behind the same interface) unlocks exact DATE/AFAIL/feedback without snapshot passes.
   Abyss's `render_device.h` is a compact model of the interface you would need.
2. **Collapse fixed pass patterns into compute** (`gs_depth_mask.h`): recognise the game's
   depth-of-field / mask / bloom / bright-pass sequences and replace thousands of sprites/triangles
   with one compute + one draw. Directly attacks the 3.1k passes/frame.
3. **Page-granular target tracking + in-place texture refresh + views inside larger targets +
   target→texture compute copies** (`gs_renderer.cpp` `acquire`/`sync`/`findView`/`texelSources`,
   `gs_memory.hlsl`, `gs_texels.hlsl`). Your alias page copies and deferred indexed expansions are
   the same churn Abyss eliminated. Compute shaders exist in SDL_GPU, so the GPU VRAM decode/store/
   load and target→texture passes are portable.
4. **Batch consecutive same-state primitives, defer render scopes, bind only on change, skip
   offscreen sprites, fast clear, fast upload paths, CLUT page caching** (§2.3). Abyss's garden
   went from 12,700 draws to ~1,100 and made 1.2 MB/frame uploads cheap.
5. **VU1 next steps:** your VU1 AOT already runs storm ~99.5% native. Abyss's block-level native
   routines + variant matching (`vu1_native.cpp`, `vu1_recomp` block tables) and **Level B**
   (draw known VU1 programs straight from VU memory, skipping VU1+GIF) are the next big levers.
   Their `vu_programs.py`/`vu1_scan.py`/`vudis.py`/`vu1_dump` toolchain is adaptable to
   Legendia's microcode.
6. **Exactness/reference harness:** CPU GS as authority + GS recording + replay + PSNR against CPU
   GS/PCSX2 software + headless `lavapipe`. Their `render_proto`/`native_replay` and recording
   format are a good template; copy early even before changing renderers.
7. **Frame rate:** `field60`-style game timestep patch (change `n=1`→`n=0`, halve per-call movers
   by class with load guard) is much simpler than renderer interpolation for 30→60; GIF rewrite /
   GPU warp for >60.
8. **Widescreen:** widen camera view window on allow-listed camera calls, 4:3 shadow matrix for
   gameplay screen-space queries, squeeze 2D around centre, skit page handling, wide-room black
   walls from a per-map outline table.
9. **Self-contained visual features:** PCSX2-format texture pack hash compatibility, xBRZ/ESRGAN
   worker with content hash + disk cache, vector redraw of fonts/icons/map corner, character-shaped
   shadows, Lanczos present, FXAA, anisotropic taps, Anime4K for movies, native FMV player.
10. **Known Legendia-specific caution:** don't assume Abyss's exact RenderWare hooks
    (`RwCameraSetViewWindow`, Im2D, VU1 program addresses/hashes) exist in Legendia. The
    *techniques* transfer; the addresses, engine structures and program catalogue must be derived
    from Legendia's own ELF/VU1 analysis.

---

## 11. Suggested reading order for the next session

1. `docs/findings/011-native-renderer.md` — sections 3.1–3.10 (design), 3.15–3.19 (in-game
   integration, targets, GPU memory, B0–B4), and the Decisions section at the end.
2. `docs/findings/006-vu1-renderer.md` — VU1 layout, native routines, lessons.
3. `docs/findings/016-vu1-gpu.md` — GPU VU1 interpreter and why only per-loop kernels won.
4. `docs/findings/021-high-fps.md` — in-between frame approaches and measurements.
5. Source headers: `src/render/render_device.h`, `gs_renderer.h`, `gs_memory.h`,
   `runtime/ps2xRuntime/include/runtime/gs/gs_backend.h`, `gs_threaded_backend.h`, `gs_levelb.h`.
6. Shader headers: `gs_draw.hlsl`, `gs_memory.hlsl`, `gs_texels.hlsl`, `gs_present.hlsl`,
   `vu1/vu1_position.hlsli`, `vu1/vu1_clip.hlsli`.
