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
