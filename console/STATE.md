# Console project state: Tales of Legendia

> Read this file first, every session, before any other step. It is the memory between sessions.
> Rules that never bend (full list in /console-reverse):
> 1. Never clean the build. No `--clean-first`, no `--target clean`, no deleting the build folder.
> 2. Never edit generated code (`ps2xRuntime/src/runner/*.cpp`) and never list or search `runner/`.
> 3. Never edit a header without the user's OK: most headers rebuild every generated file.
> 4. No destructive git (checkout, reset, clean, stash, pull) in the PS2Recomp checkout.
> 5. The run command is the one under "Active runner command". Read it, never retype it from memory.
> 6. Three failed fixes for the same problem: stop (see "Circuit breaker").
> 7. Nothing from the game gets published: disc, ELF, IRX, assets, generated C++.

## Game
- Title: Tales of Legendia
- Serial: SLUS-21201
- Region: USA
- Boot ELF name: SLUS_212.01

## Workspace paths
- Game workspace: D:\Personal\C++\tales-of-legendia-ps2recomp
- Console folder: D:\Personal\C++\tales-of-legendia-ps2recomp\console
- Disc image: (not set)
- Extracted disc (cdRoot): D:\Personal\C++\tales-of-legendia-ps2recomp\data\CD
- Boot ELF path: D:\Personal\C++\tales-of-legendia-ps2recomp\data\CD\SLUS_212.01
- PS2Recomp checkout: (not set)
- Recompiler config (TOML): (not set)
- Ghidra function map (CSV): (not set)
- Generated C++ (TOML output): D:\Personal\C++\tales-of-legendia-ps2recomp\data\output_dense

## Build config
- Host: Windows AMD64
- Build dir: D:\Personal\C++\tales-of-legendia-ps2recomp\build\tol2
- Generator: Ninja
- C++ compiler: clang-cl 22.1.3
- Build type: Release
- Runner executable: D:\Personal\C++\tales-of-legendia-ps2recomp\build\tol2\src\runtime\tol.exe
- Runner .cpp count (count only, never list): 13519 (data/output_dense)

## Current phase
- Phase: PHASE_BUILD_RUN (4 of 5: build and boot)

Phases: PHASE_SETUP (0), PHASE_EXTRACT (1), PHASE_FUNCTION_MAP (2), PHASE_RECOMPILE (3),
PHASE_BUILD_RUN (4), PHASE_IO_MENUS (5).

## Active runner command
```
build\tol2\src\runtime\tol.exe .\data\CD\SLUS_212.01 --gs=sdlgpu
```

## Binaries
| Binary | Path | TOML | Status |
| --- | --- | --- | --- |
| SLUS_212.01 (boot ELF) | D:\Personal\C++\tales-of-legendia-ps2recomp\data\SLUS_212.01 | (not set) | not recompiled yet |

## Performance baseline (session 208, build 300311e-dirty, corpus data/output_dense)
Measured with `tools/turncost.py` over the always-on `[turncost]` line. FPS = 60 * g/s, because the window
presents once per guest VBlank (not once per presenter loop).

| phase | wall | g/s | FPS | guest/pace/pres | entries/s | gsw/s | gif/s | loader |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 0 - 5.2 s | 5.2 s | 0.035 | 2.1 | 93.2 / 0 / 6.8 | 6 | 0 | 0 | - |
| 5.2 - 71.1 s | 65.9 s | 0.009 | 0.6 | 98.1 / 0 / 1.9 | 375 | 0 | 0 | 0 |
| 71.1 - 100.3 s | 29.2 s | 0.007 | 0.4 | 98.5 / 0 / 1.5 | 1936 | 0 | 0 | 1 |
| **101.1 - 199.2 s** | **98.1 s** | **0.979** | **58.7** | **98.8 / 0 / 1.2** | **2198** | **0** | **0** | **1** |
| 199.2 - 213.8 s | 14.6 s | 0.377 | 22.6 | 99.4 / 0 / 0.6 | 1689 | 0 | 0 | 1 |
| 213.8 - 238.9 s | 25.1 s | 0.38 (0.13..0.57) | 23 (8..34) | 99.4 / 0 / 0.6 | 1778 | 0 | 0 | 1 |

Whole run: PASS, 368 samples, g/s median 0.007, min 0.004, max 1.020, guest 99.4 %, paceWait 0.0 %,
presenter 0.6 %, 510,103 guest entries, gsw=0, gif=6, loader state=1 mainIters=1047.

Reading:
- It is **not** a renderer problem and **not** blocking: guest 99.4 %, paceWait 0, presenter 0.6 %, zero GS
  register writes and six GIF packets in 240 s. Nothing is waiting; the EE host thread is simply running guest
  code 100x too slowly (or the clock model charges too little).
- The port already reaches **g/s 0.98 (58.7 fps) for 98 s** whenever the guest blocks in the kernel (that window
  advances the clock through `waitForEvent`, which jumps to the next deadline unpaced). The pathology is the
  phases where the guest *spins cooperatively* instead: there the clock only advances 32 cycles per backward edge.
- **Session 208 verdict (supersedes the two lines above where they disagree):** the runtime hook is only
  **1.25 %** of the wall second (`TOL_PROBE_CKPT_CYCLES`: 46-54 ns per `checkpointDue` call) and the cycle model
  charges 27.3 cycles per safe point, i.e. it is accurate. The cost is the recompiled guest code: ~4 us of host
  time per safe point, profile flat (top-10 sites = 55 %). Also fixed: two `std::getenv` calls that ran per
  backward edge (loader start 71.1 s -> 40.4 s). See *Session 208*.
- `[yield]` probe (default on): the guest's cooperative switch `0x15231C` is `SaveThreadContext` (Ghidra: saves
  v0-v1/a0-a3/s0-s7/sp/s8/gp/ra + f0-f31 + hi/lo/SA into the TCB, sets TCB+0x1AC=1, `jr *(TCB+0x1A8)`). The probe
  prints `cur=0x00407790 alive_before=0 alive_after=0` — the guest switches to itself because no other TCB is
  alive. **The project state's "the yield is a plain `jr $ra`" is wrong** (session 208 corrected it).
- `[VU1 reserved lower] pc=0x2020 instruction=0xfffffffb` floods from cycle 8330: VU1 is executing
  garbage microcode, a rendering defect unrelated to the speed curve.

## Stubs and syscalls
Paste rows from `stubs.py scan --markdown` (/console-backend). Mark every ret0/ret1/reta0 as TEMPORARY.

| # | Kind | What | Calls | First PC | First RA | Fix tool | Where | Status |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |

## Crashes
| # | Symptom / PC | Layer | Fix tool | Strikes | Status |
| --- | --- | --- | --- | --- | --- |

## Circuit breaker
One line per open problem, kept by `state.py strike`. At 3 strikes: stop guessing.

## Known upstream issues
Recompiler or runtime bugs found in PS2Recomp itself: function or address, what the MIPS does, what
was generated, the workaround, and the GitHub issue if there is one.

## Learned patterns
Write patterns, not events: "X causes Y, fix with Z".

- **A `getenv` guarded by a counter that only advances inside the guarded block is a permanent hot-path call.**
  `if (sCount < 4000 && getenv("X")) { ++sCount; ... }` never saturates when the variable is unset, so the
  environment is scanned on every call forever. This one was 4 lines below `TOL_CLEAR_SLEEPFLAG` and cost a
  measure-fix-measure cycle to find; grep for the pattern, not the name. Fixed in `dispatchGuestBranch`.
- **Sample the host RIP, not the guest PC, to find host hotspots.** The generated code stores `ctx->pc` before
  every guest instruction, so a guest-PC sample always lands on the next guest instruction no matter what the
  host is executing. `TOL_SAMPLE_HOST` + `tools/hostprof.py` (PDB, `tol.map` fallback) names the real code.
- **A host profiler must re-pick its thread and tag samples with it.** The first version re-picked only while
  no thread was chosen (so it profiled the first 2 s of the boot forever), and the untagged histogram blended
  two near-equally busy threads into a meaningless list. Re-pick every 2 s, report per thread.
- **A PCSX2 GS dump's path-3 payload is an A+D stream, not tag+REGS.** Every 16 bytes are `{u64 value, u64
  descriptor}` with the GS register id in the descriptor's low byte; walking it as a GIFtag (REGS = descriptor
  list) mis-sizes every packet and manufactures the "REGLIST NREG=7 NLOOP=17053" garbage session 205.10 saw.
  `tools/gifparse.py --ad` reads it correctly.
- **A PCSX2 GS dump's freeze VRAM is not the displayed frame.** Three card dumps have `DISPFB2 fbp=0` while page 0
  is all zeros, and one dump's payload is 89 % `0xFF`. Trust the packet stream (upload payloads, register writes);
  treat the 4 MB snapshot as at most a hint.
- **GS transfer writes are correct until proven otherwise - verify the swizzle before blaming the engine.** The
  card art (256 KB and 32 KB) and its CLUT (1 KB) were byte-exact in VRAM (100.0 %) once the comparison used
  `GSPSMCT32::addrPSMCT32`, not a linear walk; a linear compare reports 75 % and looks like data loss.
- **PCSX2 hotkeys need the render area clicked first.** `AppActivate`/`SetForegroundWindow` alone are refused by
  Windows; a click inside the window plus `Alt` unlocks focus, after which `SendKeys` works.
- **`ninja` says "no work to do" after restoring files from a backup**, because the copy keeps the backup's old
  mtime. Touch the restored files or the rebuild silently keeps the old objects.

- **A thin band of correct art plus unrelated UI in the same frame means the presenter is reading the wrong
  VRAM page, not that the guest drew wrong.** Prove it by disabling the page-selection heuristic
  (`TOL_DISPLAY_RETARGET` is now opt-in): the same frame went 11.8 % -> 85.6 % non-black, full height, and the
  stray "PRESS BUTTON" block vanished. `drawn`/`ownsAnything` means "this page has GPU content", which every
  **texture upload** satisfies - so any "prefer a drawn page" heuristic will happily present a texture page.
- **A `std::getenv` on a per-guest-safe-point path costs the wall clock.** UCRT's `getenv` scans `_environ`
  (114 entries here) and was measured at 3.56 us/call standalone, ~0.6 us/call in situ. Two of them sat in
  `PS2Runtime::eeCheckpointDue` and `EeScheduler::checkpointDue`, i.e. once per backward edge and once per
  inter-function transfer. Hoisting them to `static const bool` made the pre-loader phase 1.7x faster
  (loader start 71 s -> 40.4 s, `state=3` at 62 s instead of never inside 240 s). Fix with: hoist any getenv
  that is not already behind a `static`, and never put one in a per-item path.
- **`guest%` in `[turncost]` cannot see host scheduling.** `g_tolUsGuest` measures *elapsed* time inside
  `enterGuest`, so a descheduled thread still reads as 99 % guest. Measure CPU separately (`Get-Process`
  `TotalProcessorTime` / wall) before believing "the guest is 99 % busy".
- **The port already runs at real time whenever the guest blocks** (measured g/s 0.98 for 98 s of a 240 s
  boot). `waitForEvent` jumps the emulated clock to the next deadline, unpaced, when nothing is runnable.
  Only the "always runnable" phases dilate. Do not "fix" the clock model; find what keeps the thread runnable.
- **Not every slow phase is a spin.** `TOL_PCHIST` on the slow phases named LZSS (`FUN_001f74e0`), the libc
  block copy (`0x109144`), the `0x3DB660` slot accessor (`0x3344a0`) and the 60 Hz poller family
  (`0x27b140`/`0x289e10`). That is asset loading, not an idle loop, so an idle-skip heuristics would have
  skipped real work.
- **Three subsystems are compiled with no optimisation flag.** `ninja` FLAGS show `ps2_iop` (the whole IOP
  LLE interpreter), `src/gfx/**` (GS state/transfer/sdlgpu) and `src/runtime` (main.cpp, tol_overrides.cpp)
  built as `/EHsc -std:c++20 -MD`, which is clang-cl's -O0 default. `ps2_runtime` and the 13,519-TU corpus
  are `/O2`. Give the unoptimised targets an explicit -O2; it does not touch the corpus.
- **Instrument before attributing.** `[preempt]` showed only 283 preemptions in 45 s, which killed the
  "preempted on every edge" theory in one run. A microbenchmark said getenv cost 3.56 us; the in-situ A/B said
  1.2 us for two calls. Trust the in-situ delta.

## Dead ends
What was tried, what happened, why it is not the answer. Read before trying something "new".

- **Preemption per edge** - false. `TOL_TRACE_PREEMPT_DETAIL` over 45 s: 283 preemptions, dcyc avg 1.46M
  cycles, all landing on VBlankStart/VBlankEnd boundaries (147456 = kVBlankDurationCycles).
- **The EE thread being starved of CPU** - false. 3.4 GHz Ryzen 5700X (15.6 G ops/s measured); the EE thread
  holds 0.93 of a core. A second thread (Highest priority, 0.73 core) is real, but it runs on another core and
  `--mute` does not change it.
- **`TOL_EE_CYCLE_SCALE` as a fix** - diagnostic only: it made the 4th-create block 44.9 -> 23.6 s at 8x but
  changes the guest's timing assumptions, and 32x made the boot worse.
- **Global host-time VBlank (`TOL_HOST_VBLANK=1`)** - stops the boot before the loader starts (loader state=0
  with paceWait 48-58 %). Reproduced from the user's own `logs/pace1..pace5` runs, which all reached
  g/s ~1.0 and never started the loader.

## Session log
- 2026-11-29 14:31  state file created by state.py init
- 2026-11-29 14:31  active runner command set
- 2026-11-29 14:38  phase -> PHASE_BUILD_RUN
- 2026-11-29 14:38  baseline#1 240s: PASS, g/s median 0.007 (FPS 0.4), guest 99.4% pace 0.0%, gsw=0 gif=6, loader state=1 mainIters=1047; BUT 101-199s ran at g/s 0.98 (58.7 fps) -> the clock already tracks real time when the guest blocks. log console/runs/20261129T133205Z.log
- 2026-11-29 14:56  F1 applied: TOL_TRACE_SPIN + TOL_NO_CKPT_FADE hoisted out of the per-edge path. loader start 71s->40.4s (1.7x), state=3 at 62s. getenv=2 per safe point, measured 3.56us standalone / ~1.2us for both in situ.
- 2026-11-29 14:56  profiling: 17.82M safe points in 130s (124k/s), 27.3 cycles charged per edge (model is correct), 8.06us host per safe point. preempt 283/45s (not the cause). EE thread 0.93 core. found ps2_iop + src/gfx + src/runtime built at -O0.
- 2026-11-29 15:04  F2 applied: ps2_iop (IOP LLE interpreter), src/gfx/** and src/runtime (main.cpp, tol_overrides.cpp) were compiled with NO -O flag (clang-cl -O0 default); now -O2 -fno-strict-aliasing -fwrapv. Corpus and ps2_runtime already /O2, untouched. Also added TOL_SAMPLE_MOVIE=<seconds> = time-weighted guest-PC profile for any phase.
- 2026-11-29 15:16  env audit: 550 getenv sites / 264 variables -> docs/env-vars.md (A=75 B=109 C=26 F=54). 24 per-call sites flagged hot; nothing deleted without tracing. tools: env_audit.py (scan/hot/refs/classify), turncost.py, sample_profile.py.
- 2026-11-29 15:34  F3: full rebuild WITH debug symbols. TOL_GENERATED_OPTFLAGS now '-O2 -gcodeview -msse4.1 -fno-strict-aliasing -fwrapv' (was -g0); ps2_iop/gfx/tol also -gcodeview; tol links /DEBUG /PDB:build/tol2/src/runtime/tol.pdb /MAP:.../tol.map. New src/runtime/host_profiler.{h,cpp}: TOL_SAMPLE_HOST[=ms] suspends the busiest thread, reads RIP, resolves through the PDB; tools/hostprof.py reads it.
- 2026-11-29 17:10  FIXED 744cbb7: presenter was substituting texture pages for the scanout page (35 retargets/90s). Retarget now opt-in + stride/PSM filters + origin preserved. Same frame: 11.8%->85.6% non-black, full height, no BUTTON artifact. Cards still ~3% = separate card-art upload defect.
- 2026-11-29 18:40  session 210: built tools/gsdump.py + gifparse.py + gsvram.py + printany.ps1; got reference ground truth from GS dumps (card art = 256x256 CT32 IMAGE to dbp=14976, 128x64 every frame; CLUT to dbp=14960 16x16/8x2; persistent TEX0_2 tbp0=14976 psm=19 tw=th=9). Port receives the SAME transfers and lands them 100.0% byte-exact in VRAM (verified through the CT32 swizzle). Port binds psm=20 (PSMT8 256x128) instead of psm=19 (PSMT4 512x512) for that draw and expands it once, black (palette[0]=0x00000080). No missing function in the upload path. New probes: TOL_TRACE_TRANSFER, TOL_DUMP_XFER (+VRAM at transfer), TOL_TRACE_TEXINVAL. See ps2_project_state.md Session 210.
- 2026-12-11 12:45  session 214: post-film gate measured - at the film end the boot loader re-runs unit 1 ([cardinit] mode=1) and the main thread often dies on a non-dispatchable scheduler pc (0xcb8..0xe9a, sp=0x1ffff40, top-of-stack $ra); TOL_RET_REPAIR does not see it. Loader state is 0x63D864 ("TTL LOOP" in the async-load manager), re-set by the guest (clearing is not a fix). Stage-keep avoids the crash but is black. Next: CRI member read (Option B). log console/runs/20261211T113015Z.log
- 2026-12-11 15:20  session 214 fix: FUN_001A35F0 epilogue (0x1A36A0) return repair, tid 1 only, restores the single call site's continuation 0x1A152C (installMovieStreamReturnFix, default on). Verified: [movieret] fired on 0xD02 at the film end, 0 bad pcs, guest 99.8% past it, IPU decode commands and 2 new GIF submissions. Remaining class: return to pc 1 (212.24). log console/runs/20261211T141302Z.log
- 2026-12-11 16:30  session 214b: post-film now reaches the reference title-state object (4th unit, vtable 0x3D4750) with 0 bad pc, IPU commands and +193 app frames. Title chain start FUN_002062A0 (vtable 0x3D47D0+8) never entered; started it with TOL_TITLE_CHAIN (manager 0x63DCF0, +0x70 was garbage) -> chain reaches 0x259B20 but not ResumeThread(6); TOL_TITLE_RESUME6 wakes tid 6 which idles. Next gate: 0x259500 receives a2=1 instead of the work buffer. logs/s214/*, runs 20261211T145545Z / T152727Z
- 2026-12-11 18:05  session 214c: a2 at 0x259500 is a caller leftover (dispatcher passes only a0; 0x259500 ignores a1/a2) - hypothesis disproved. Real title command path verified: 0x259B20 -> 0x258E88 -> 0x1B75D8(6) -> table 0x49C820[6]=0x198BF8 -> FUN_00198B20 wakes+resumes tid 6. Measured: chain reaches it 4x, tid 6 runs and is re-suspended, but its loop calls service table 0x49C6A0 slot 6 (0x1B7888) which returns 0, so it idles at 0x198FD0 and draws nothing. Next: populate slot 6 (and hooks 0x49C860/0x49C868). log console/runs/20261211T165214Z.log
- 2026-12-11 21:50  session 214d: stream service instrumented - slot 6 entry {0x259500,0}; FUN_00259500 passes its gates; FUN_00259848 skips its only entry 0x3B9A7C because manager+0x24 (0x3B9A34) is 1 (e64=0). Set by FUN_00259A98(param,1) in the unit-start chain (0x259B20 / 0x258F20) around a SleepThread at 0x19A1A0; the reference's VBlank wakes it, the port does not. Added a per-VBlank pump (g_tolPerVBlankFn + TOL_TITLE_WAKE) that wakes sleepers and resumes tid 6 at 0x198FA0; it runs (resumed6=6) but the service still executes once and the entry stays skipped. Next: watch tid 6 turn pcs and the 0x199268 caller. log console/runs/20261211T204005Z.log
- 2026-12-18 15:05  session 215: title logo + PRESS START now draw! Root cause: remaining macro-mode vlqi/vsqi helpers (15BEE0, 15C780, 15C7B0, 15C090) were not overridden, so VU0 q27..q30/title transform were zero. Overrides added; q0 matches reference seed; screenshot logs/s214/vramtrace4/frame_007440.png shows logo/PRESS START/copyright over teal gradient. Remaining defects visual: faint/dark logo+text, stray gold/red polygons, missing green-foliage background. Extra overrides (104510/550, 15BFF0, 15C6E0/700/720, 15C7F0) disabled: they raised the intermittent film-end pc=1/0xE6A crash rate. log console/runs/20261218T150220Z.log
- 2026-12-18 17:55  session 216: reference title live = water-ripple MPEG video + bright blue logo/cream text + PRESS START/copyright (foliage is another phase); missing foliage/water = IPU video gate (title background MPEG-2, Session 197), not sprite CLUT. Title burst draw keys are boot-card/text/fade pages (14976 sepia card, 15744 glyph tiles, 10752/11648/11904 composites); page14976 gets broken 256x256 CT32 IPU frames every host-movie frame. Intermittent pc=1 crash at wall~100s kills 2/3 runs before title; HOST_MOVIE_SPEED=2 survived one run with titleent=7/titlespr=26 but overlay not presented. New probes: TOL_TRACE_DRAWS_AFTER, TOL_DUMP_VRAM_AFTER, TOL_DUMP_TITLE_VRAM_DIR, TOL_WATCH_FROM_FRAME, TOL_TITLE_AFTER_EOF; maybeQueueTitleChain from VBlank pump. log console/runs/20261218T164614Z.log
- 2026-12-18 20:05  session 216 addendum: emulator order root cause found: movie node 0x63D890 built at wall34.0 but its show/start vtable+8 callback FUN_002062A0 is never dispatched -> manager state 0 -> FUN_00206210 says done -> movie stage exits in 0.4s -> loader builds fallback wait node 0x2055B0 (same address) and its 901-iteration loop times out at wall97 (hostmovie content only ~63s), replaying unit1/crashing while host movie runs to ~147s; forced TOL_TITLE_CHAIN then fires late. TOL_MOVIE_SHOW_FIX=1 invokes 0x2062A0(0x63D890) on first 0x206310 update (keep manager +74=5), stage stays alive 68s no fallback, mainIters ~60/s. TOL_MOVIE_SYNC_HOST=1 ties done to host EOF; combined run crashed at 34.8s pc=1 sp=0x423490 (needs dispatch instead of direct show call). Also TOL_TRACE_MOVIE_CLOCK + TOL_HOLD_PUMP_MS added. logs 20261218T184412Z (clock), 20261218T185556Z/185809Z (show fix), 20261218T190000Z (show+sync crash).
- 2026-12-18 21:20  session 216: committed baseline 6679500 (submodule 65f6ccf); movie show callback FUN_002062A0(0x63D890) returns but FUN_00206210 still returns done=1 immediately, so fallback 0x2055B0 still runs; queued invocation hangs; forcing 0x206310 loop live (TOL_MOVIE_SYNC_HOST) exposes CRI/DVD slot-5 server thread crash pc=1 sp=0x423490 s0=0x49c790 (log 20261218T190000Z). Next emulator blocker before logos->movie->title and title-video/color recheck. Added TOL_TRACE_MOVIE_DONE/TOL_HOLD_PUMP_MS/TOL_MOVIE_SYNC_HOST experiments. logs 20261218T211717Z.
- 2026-12-21 18:54  session 219: features regrouped under src/runtime/features/{common,boot,movie,menu,app,graphics,io,execution}; ReturnRepairFeature + MovieStageGateFeature + TitleMenuFeature/classes extracted from tol_overrides.cpp (no title/menu branches or hooks there). Build OK; speed-4 menuspam PASS menu screenshot logs/s218/refactor_check/frame_003600.png (log 20261221T184420Z). Scripted CROSS stays on menu (newgame_probe/frame_004200.png, 20261221T185004Z): blocker FUN_00152B70 overwrites 0x496AC8 (held) / 0x496ACC (prev) / 0x496AD0 (edge) every frame from zero libpad read FUN_0012E968/FUN_0012EA40.
- 2026-12-24 10:14  session 220: added decoupled features/input/pad_input_bridge.{h,cpp} (PadInputBridgeFeature) wrapping game pad update FUN_00152B70 and recomputing port0 held/previous/pressed/released from ps2PadHeldMask() with game Cross/Circle+logical-bit encoding; removed old title-only 0x496AD0 mirror. Clean scripted flow confirmed: logs/s218/confirm_probe frame_002100 title -> frame_002400/2700 menu -> single CROSS @guest3601 -> frame_003000 fade out, console/runs/20261224T101357Z.log. Next blocker after confirm: black screen + [guest-branch:missing-target] pc=ra=0x1 sp=0x1ffff40; mainIters frozen.
- 2026-12-24 14:30  session 222: return_repair S-reg shadow restore now unconditional for all shallow sites; alias wrappers 0x1EE600/0x1EE810 verified; added TOL_WATCHDOG, TOL_TRACE_ALIAS, TOL_TRACE_VIF1CHAIN. New Game now reaches field loading (outcome A: loader 1/6, scene tree site=11, 6.6 MB VIF1 field chains; magenta frame 2600/diagonal line artifacts; stalls in processVIF1Data at pos 5.16 MB; host AV in runs 23/24) or misses the transition (outcome B: black idle, loader 0/10/0, mainIters advancing, xfer tick-pump 512/597, site=7/movieret repairs). Next: instrument slow VIF1 command in the field chain and profile VIF1/GS/VU1 costs.
- 2026-12-24 10:53  session 221: fixed New Game transition return-address crashes in features/execution/return_repair.cpp: added shallow-site tracking for FUN_001AD2E8 (frame 0x30), FUN_0019B978 (0x10), FUN_002151B8 (0x10), configurable frameSize, templated site thunks, tail-jump $-ra repair, and accepted saved return 0 as RPC callback completion. Traced failures pc=1 -> pc=0xE7C -> pc=1 (FUN_001AD2E8/FUN_0019B978/FUN_002151B8 epilogues, sp=0x1FFFF40); after fix missing_target=0 in console/runs/20261224T104817Z.log and 20261224T105332Z.log, real repairs logged (site=2 resume savedRa=0xA9A44; site=0 resume savedRa=0x165290). Guest continues busy after New Game fade, screen black (next state to inspect).
- 2026-12-24 21:30  session 223: fixed XGKICK (up-front PCSX2 PATH1 scan, 16 KiB cap, invalid cancel, C+2 timing), GIF FLG=3 as IMAGE, VIF1 UNPACK PCSX2 semantics (V2 dup, V3/V4 lane, V4-5, STCYCL, STMOD, masks), SDL GPU descriptor crash via backpressure. Field (run25) coherent deck/sea matching PCSX2 (corr ~0.52); native GPU capture matches CPU compose; dark top sky/backdrop band + offscreen fbp=508/509 draw storm (1.7M draws, ~6.8 fps) remain; Outcome B intermittent. Temporary TOL_TRACE_GSDRAWS_MAIN reverted and build green.
- 2026-12-25 01:38  session 224: fixed title logo depth aliasing (touchesDepth/invalidateDepthAliases, live !undefined depth views only; flush+retire depth before colour writes; title logo/PRESS START/copyright verified), GS AFAIL (ATST=NEVER KEEP/FB_ONLY/RGB_ONLY/ZB_ONLY; fades now blacken debug map/field), GS DATE (target snapshot sampler on non-fetch SDLGPU path; rejects test=3D001 debug-map strips; DQ8 fetch keeps subpass), IIP=0 flat colour. Removed SW pixel trace + probes; build green. Verified full SDLGPU 250s run (console/runs/20261225T003340Z.log): black bg beige box `Senel / Take...this!` at guest ~3455-3575 (logs/s223/final_shots/frame_003575.png) and full field deck/sea/character/rain at ~3695-3937 (frame_003937.png); field ~5-7 fps after touchesDepth fix (offscreen 78k-primitive/frame storm remains active blocker: fbp=508/509 + 225..399, passes≈draws, skipping offscreen fbp!=0/224 gives clean field 11-27 fps, see logs/s223/skipoff2_shots/frame_003977.png). Outcome B timing miss remains.
- 2026-12-26 11:55  session 225: manual --gs=sdlgpu run (logs/s223/live5) is not hung: after New Game, black phase lasts ~2.5-3 min because guest packet builders FUN_0013f880/FUN_00144620/FUN_001456f0/FUN_0020fe10 run at g/s 0.07-0.1 (vblank/s 2-6, mainIters/s<1); dialogue box appears at frame_008200 then Senel / Take...this! at frame_008800. Scripted CROSS/START spam reproduces Outcome B (0/10 black, mainIters/s~137, site=7/movieret repairs) and Outcome C [missing-target] pc=ra=1 sp=0x1ffff40 on tid=1 after 1/6/1 (trace ...0x1ee600->0x114720->0x118628->0x2151b8->0x2151b8); site-4 ret4 trace is all tid=-1 sp=0x1FBFFF0 ra=0 and not the crasher. Added opt-in g_tolMissingDispatchHook + TOL_TRACE_SHADOW (return_repair.cpp/EeScheduler.cpp: active shadows, last 32 turn starts, stack 0x1FFFEC0.., block/makeReady badpc) and TOL_TRACE_RETBAD (ps2_runtime.cpp). At crash shadow table is empty and no [retbad] fires; new turn-ring/stack dump built, next run needed to identify untracked top-level/blocked context producing pc=1. Build green; uncommitted host return_repair.cpp, submodule EeScheduler.cpp + ps2_runtime.cpp. See PS2_PROJECT_STATE.md Session 225.
- 2026-12-26 15:30  session 226: Outcome C pc=ra=1 sp=0x1FFFF40 fixed: FUN_001689c0 (frame 0x30) saves ra at shared 0x1FFFF30; registered as shallow site 14 in return_repair.cpp, hoisted TOL_TRACE_SHADOW checks. Fast x4 movie run (logs/s226/fast_err.txt) site14 entry/resume-done clean, missing-target=0 retbad=0; no crash into field-load slow phase; manual field window observed. Build green, uncommitted.
- 2026-12-26 17:30  session 227: title/menu perf pass: block-precise pending draw/CLUT hazard tracking, region-precise CT32 target page resolves, direct sampling for REGION_CLAMP/clipped UV sprites, GPU palette refresh for large indexed textures (cached R8 indices + gs_index8 branch + verified fast P4 row reader), cached all hot std::getenv checks in runtime/backend, pooled resolve download buffer, merged staged texture uploads into draw command buffer, deferred page-import copies, conditional host-write flush. Title ~12 -> ~33-37 fps, menu ~30-38 fps; title/menu screenshots verified (logs/s227/final_shots). Build green, uncommitted.
- 2026-12-27 02:00  session 227: gameplay/storm pass: per-page version alias sync with contiguous-run page copies (90k->~7k copy calls/frame), per-surface DATE snapshot reuse with dirty-rect copies (12.5k->~36 feedback copies/10f), batched queued GPU palette expansions in draw flush command buffers (no per-update submit/global palette upload serialization), exact batch written-page marking, cleanup of temp diagnostics. Storm fps ~1.7-2.9 -> ~3.3-3.6; visual checks match (logs/s227/shots_gp53 dialogue/title/menu frames). Remaining storm bottlenecks: alias flushes/import CPU, 2.6-2.9k render passes/frame, guest-side tile submission; build green, uncommitted.
- 2026-12-28  session 228: fixed missing title water (GPU palette upload staged sizeof(std::vector)=~24 bytes instead of 1024-byte 256-entry CLUT; queuePaletteUpload fixed palette bytes); storm pass: in-stream deferred alias view import (`prepareColorViewDeferred`) + host-write marker guard, per-flush refresh dedupe, preserved preparedColor after flush, page-indexed markDrawn + GsPageSet::intersects, deferred texel/clut invalidation reverse index. Storm ~4.2-6.2 fps (e.g. 4.9 fps at 24.4k draws/10f) vs 3.3-3.7; mark path 138->63ms/10f, loop 334->~210ms/10f; title/menu/dialogue visuals verified (logs/s228/final_verify*, final_verify2); build green, diagnostics removed, uncommitted.
- 2026-12-28  session 228 addendum: investigated slow "Take...this!" typing. Text advances 1 char per rendered frame; each dialogue frame ~300ms due to storm (4.7k batches, 3.07k passes, ~56k primitives/frame); per-letter cost tiny (~3 transfers +1 partial update +1 flush). Added target identity lookup map and disjoint DATE batch merge + stale-intersection snapshot copy (~5% fewer passes); dialogue visual verified logs/s228/text_final_verify2/frame_014000.png. Remaining slowness is storm draw/pass + guest/VU1 submission. Build green, diagnostics removed, uncommitted.
- 2026-12-28  session 229: storm/VU1 perf: hostprof storm showed VU1Interpreter ~38% GameThread, blocker GSThreadedBackend Command vector realloc; recorded local VU1 profiles (build/generated/SLUS_212.07-vu1, 17 routines) and reconfigured build/tol2 -> ~99.5% native VU1; backend fast same-state draw reuse, vector queue growth fix, GPU sync default 64, pipeline-key cache; removed corrupt direct indexed-from-target sampling (keep deferred expandIndexed8 + direct CPU palette path). Title ~60fps; storm heavy blocks 6.0-9.3fps (vs ~4.2-5.1), backend 83-85%; visuals title/menu/field verified, no temp diagnostics left. Build green, uncommitted.

- 2026-12-30  session 230: fixed New Game intro VU0 sprite path + black dialogue background. Completed VU0 macro data-memory overrides in features/graphics/vu0_sprite_loaders.cpp for all dense-corpus vlqi/vsqi helpers (0x15CB70/CBB0/CC00/CC50 loaders, 0x15C7F0/C830/C8C0/C9B0/C9F0/CA80 matrix helpers, 15BEE0/BF60/BFF0, 15C6E0/700/720 lanes, 15C740/60/780/7B0, 15C090, 104510/550): portrait/sprite transform now matches PCSX2 native rect and renders solid. Fixed SdlGpu submit fast-path cache reusing a vertex-alpha-derived FIX blend constant across primitives with identical GSDrawState but different vertex alpha (tint alpha 0x1a then black fade alpha 0x7f), restoring black-background `Senel Take...this!` dialogue; verified clean logs/s229/fix3_shots + fix5_shots (title water/menu, black+box, Cross -> deck -> solid Senel/Shirley portraits), storm 5.7-8.9 fps on storm_pad_long, diagnostics removed, build green, uncommitted.
- 2026-12-30  session 231: storm pass-count reduction: fixed DATE merge (alpha-write invariant + exact pixel mask gs_pixel_mask.h) and deferred-index8 merge (destination/source page-disjoint hazard); removed all temporary profiling/passbrk/import/date diagnostics + sdlgpu_profile.h. Heavy storm passes 32.3k -> 20.5k/10f, DATE copies 13.8k -> 2.0k/10f, batches 83k -> 37k/10f, fps ~6.9 -> ~7.2-8.1 (light storm 12 fps); storm deck visual verified. Build green.
- 2026-12-31  session 232 (audio): native CRI ADX/AHX path ported from ToA. Added src/cri_audio (cri_mixer.{h,cpp} driver arithmetic, cri_engine.{h,cpp} PS2RNA 1.26 host transport/mixer, cri_audio.{h,cpp} installs overrides for ExecServer 0x1b43e0 / GetNumData 0x1b41c0 / GetNumRoom 0x1b4158 / SetTransSw 0x1b3f30, adx_hd_upsampler.h 32-tap sinc for sub-48k voices, cri_audio_selftest.cpp). Mix added into ps2_native_iop's raylib stream via ps2_native_iop_set_host_mix; application.cpp calls tol::cri_audio::install. Env TOL_CRI_AUDIO (native default; cri/0/off disables), TOL_CRI_RESAMPLE (sinc default; off/linear driver converter), TOL_CRI_AUDIO_DUMP. Selftest PASS (mixer, rates, upsampler counts/wide mix); syntax checks pass; game not run (rendering build in progress). KORG/Sound Kit path and SPU2 routing remain (SPU2 core 0 MMIX/BVOL not programmed by short-circuited IxAudio). Details docs/audio-cri-native.md.
- 2026-12-31  session 232 addendum: movie audio implemented in src/cri_audio/movie_audio.{h,cpp} (SFD demux + ADX decode of MOVIE.AFS member 0, mixed while hostMovieActive; movie_audio_selftest PASS 5113872 frames @48k, first second non-silent; live fast-movie run raw dump 342999 nonzero samples peak 28588). KORG root cause found: fn0 binds IOP->EE server 0x90000302 registered by game libsif thread 0x218908 (handler 0x2188c0); LLE sifBindRpc only checks runtime EE registry and LLE sifCallRpc is -1, so removing short-circuits times out; short-circuits restored. Needs IOP->EE SIF RPC bridge. Build green after incremental rebuild; listening run (movie audio) launched.
- 2026-12-31  session 232 addendum 2 (audio env gate + KORG bridge): all new audio/IOP/SPU2 paths are now opt-in and default off: `TOL_CRI_AUDIO` (native CRI; unset = old CRI path), `TOL_MOVIE_AUDIO` (movie ADX), `TOL_KORG_BRIDGE` (IOP→EE SIF RPC bridge + interrupt-owner/resume-delivery IOP/SPU2 fix). Default-off `tol_audio` run shows no audio/bridge logs or scheduler changes. With `TOL_KORG_BRIDGE=1`, 25 s run: KORG fn 0/0x0A/0x3C/0x36 complete, 12 RPC replies, 0 timeouts. `tol_audio` target marked EXCLUDE_FROM_ALL so default `tol` build is unaffected (`tol.exe` untouched). Docs: docs/audio-cri-native.md.
- 2026-12-31  session 233 (storm perf WIP): storm scene is reachable by idling on title into attract mode (no TOL_PAD_SCRIPT); `storm_pad_long` now exits title to NEW GAME menu in the fast build and never reaches storm. Added lazy page ownership sync/cache, async Finish, native present pre-sync fix, fused sprite append in bulk run, merged sample-coverage page marking, direct CT32 block-bit formula, tryDeferred last-entry cache, skip palette rebuild on texel-only updates, WriteRunCT32 row/pair fast path, kMaxBatchesPerSubmit=4096. With TOL_PROF2 heavy attract storm (33k draws/10f) ~17.5 fps, worker proc ~42ms/frame (was 49.4), worker idle ~15ms/frame, wall ~56ms/frame; prof/frame: bulkRun 7.6, submit 8.2 (texAcq 2.9, tryDeferred 1.75), flushOutside 17.9 (passBegin 3.4, pipeline 1.3, sampler .7, draw 2.15, expand 1.55, date .7, prepCopies 3.3 incl syncRecord 2.2, chunkSetup 1.8, chunkVerts 1.27, submitCmd 1.12), uploadImage 4.5 (patchHostWrite 2.15, transfer upload 1.12), displayPresent 5.6, preparePresent .17. Native storm captures showed black/Senel dialogue frames; composed + TOL_PROF_TEX/TOL_STATS_CLASSES/patchx/copypairs diagnostic run was stopped mid-way (log cap11_err.txt, s237 capture). Temp profiling/probes still in tree. Closed emulator + Ghidra on user request; machine shutting down. Resume from PS2_PROJECT_STATE.md Session 233.
- 2026-12-31  session 233b (continuation): pulsed pad `combo_pulse_pad.txt` (START+CROSS 200 every 500 ticks) reproduces ship-deck storm gameplay with queue4 reliably (captures logs/s269.storm1..5: black+`Senel Take...this!` box -> white wipe -> ship deck + `Shirley! Stay inside!`; visuals match storm layout). Queue16 default (application.cpp 4->16 MiB) raises storm-only avg ~18.4->~22.7 fps (at ~29k avg draws; heavy 33-38k 19-22 fps, still <30). Added direct-mapped texture key cache, aligned worker staging/coalescing (kStageCommands16, 200us wait), removed hot profiling/timing overhead (ProfTimer no-op, syncNow zeroed, bulk rdtsc removed, passByBase removed, direct CT32 block formulas, conservative per-run tap bbox), `TOL_SMALL_GPU_PALETTE` toggle. Storm diagnostics: per 10f at ~22.5k draws -> ~12.35k passes (target breaks 4100, expand 2240, date 1007, ~4.8k sync-induced pass breaks) and ~4110 copy calls/10f (4980 pages) with top pairs 336->336 (720p/405c), 0->508 (560p/110c), plus ~450 small tail pairs; copy-free page-mapped target sampling or shared page storage needed for 30 fps. Build green; temp instrumentation remains to clean. See Session 233 continuation in PS2_PROJECT_STATE.md.

