# Session 210 handover — the boot's cards, logos and movie are not rendering

**Mission:** make the three startup cards (namco / moth / Sofdec+IBM), then the opening movie, render
correctly — or prove exactly which functions are missing. Thorough verification only: every claim must be
reproduced on both the port and the reference (PCSX2 / Ghidra), never assumed.

Read in this order: this file, then `ps2_project_state.md` § *Session 209* (especially **209.7**), then
`console/STATE.md` (rules header + Learned patterns). Do not re-derive what is written there.

---

## 1. Where the tree is

| item | value |
|---|---|
| last commits | `744cbb7` presenter fix · `140acc1` session 208-209 checkpoint · submodule `a1a17e7` |
| corpus | `data/output_dense` (13,519 TUs), `-O2 -gcodeview -msse4.1 -fno-strict-aliasing -fwrapv` |
| build | `build/tol2`, clang-cl 22 + Ninja + lld, `/DEBUG` + `tol.pdb` (475 MB) + `tol.map` |
| `M thirdparty/PS2Recomp` | only the user's untracked `ps2xRuntime.zip`; the gitlink is correct |

## 2. What is already proven (do not re-investigate)

1. **Speed is not the problem any more.** Boot runs ~3x faster than the session-208 baseline (median g/s
   0.022, loader `mainIters` 894 at 150 s). Remaining cost is the recompiled code, not the runtime
   (`checkpointDue` is 1.25 % of wall). Leave it alone.
2. **The display page is now correct** (commit `744cbb7`). The presenter used to substitute *texture pages*
   for DISPFB2's page 0; that is why a frame showed a thin band of movie art plus a "PRESS BUTTON" prompt and a
   photo thumbnail. With the retarget now opt-in, the same frame is **85.6 % non-black, full height/width**.
   If you see a band/stray UI again, check `TOL_TRACE_GSPRESENT` before anything else.
3. **The movie is one static frame.** The IPU is initialised but never fed a picture (session 207.12/207.13
   got the decoder reading real MOVIE.AFS bytes; no IDEC/BDEC, no IPU_FROM, no per-frame pump). That is a
   *separate* blocker from the cards.
4. **VU0/VU1:** session 205.8 measured the card's vertex transform as correct (36 of 2304 bytes differ, Z only).
   But VU1 still executes garbage microcode from the first frames
   (`[VU1 reserved lower] pc=0x2020 instruction=0xfffffffb` at cycle 8330) — that corrupts sprite transforms
   independently and must be explained.
5. **Last recorded state where a card drew as a full panel: session 199.15** (`cl=8 fbp=224 tme=1 tbp0=14976
   tbw=8 psm=19`, written≈[0,0..341,424]). Something between then and session 205 removed it.

## 3. What is broken, measured today

* `TOL_TRACE_TEXUPD=1` (100 s): **only two** texture updates in the whole run, and the card page
  `tbp0=14976` gets a **256x128 region with 1,066 visible texels out of 32,768 (3.3 %)** at t=0, then nothing.
  The logo art never lands in the page the card draw samples.
* Disc I/O is healthy in the same run (544,768 / 522,240 / 389,120 / 262,144-byte AFS reads all complete), so
  the art is in RAM and the break is in the **upload / binding** stage.
* Card phase renders ~3 % non-black (white pixels appear ~18-22 s), then the movie frame at ~26 s.
* Session 205.9/205.10 found: `FUN_001593A0`'s sentinel branch emits **RDRAM pointers as TEX0 descriptors**
  (`desc[0..2] = 0x015E_xxxx`), and a **411 KB non-GIF block** is parsed as REGLIST/NLOOP=17053/NREG=7,
  flooding `TEX0_2` with impossible PSMs (31/47/63). Both are upstream of the binder and still open.

## 4. The plan (in order, each step gated on a measurement)

**Step 1 — Reference ground truth for the card, in PCSX2.**
Break at the card entry (`0x204240`, mode 1/2/3) and at the draw path; capture at the card frame:
- the exact VRAM contents of the card's texture page (tbp0 14976) — dump the page, not the ELF,
- the TEX0/CLUT register values actually latched for the card draw,
- the call chain that uploads the card art (GS IMAGE/DIRECT vs VIF1 vs CPU local-memory writes),
- and the LZSS decode call that produced it.
Tools: `tools/ps2dbg.py status|pause|bp|watch|dump`, `tools/pcsx2_trace.py <sec> <addr[:cond]>`,
`tools/ref_*.py`, `tools/callers.py`-style scans over `data/output_dense`. PCSX2 auto-pauses when minimised —
keep the window focused.

**Step 2 — The port's same chain.**
Trace the *identical* addresses in the port (`TOL_TRACE_PC=...`, `TOL_TRACE_CALL=...`, `[texupd]`, `[gsdraw]`)
and diff. The user's hypothesis is that **functions are missing**: check
`TOL_TRACE_PARK=1` / `[guest-branch:missing-target]` / `[badpc]` first — a missing dispatch target shows up
there. If a function is simply never called, the divergence is one call earlier, not a dispatcher bug.

**Step 3 — Classify, then fix with the right tool.**
TOML binding → game override in `src/runtime/tol_overrides.cpp` → runtime `.cpp` under
`ps2xRuntime/src/lib/` → recompiler (last resort, hours). Verify by `[texupd] visible` jumping from 1,066 to
tens of thousands, then by capture.

**Step 4 — Movie.** Only after the cards are right: feed the IPU per frame (session 207.13's host-stream pump
is the closest working state) and verify `IPU_CMD=0x30000000` (VDEC), `IPU_FROM` start, `ipu-dma != 0`.

## 5. Commands that work (copy exactly)

```powershell
# incremental build - NEVER clean, never delete build/tol2
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >NUL 2>&1 && ninja -C build/tol2 tol'

# run (note the = on --arg; " --arg --gs=sdlgpu" is parsed as an option and fails)
python .opencode\skills\console-tester\run.py boot --runner build\tol2\src\runtime\tol.exe `
  --elf data\CD\SLUS_212.01 --seconds 100 --arg=--gs=sdlgpu `
  --cwd "D:\Personal\C++\tales-of-legendia-ps2recomp" --out console\runs --tail-chars 200

# window capture (PrintWindow with PW_RENDERFULLCONTENT; other scripts grab whatever is on top)
powershell -NoProfile -ExecutionPolicy Bypass -File tools\printwin.ps1 -Base "$PWD\logs\x\f40" -Title "TOLRecomp"
python tools\png_probe.py logs\x\f40.png 48 20        # colour census + luminance map (no image model needed)

# speed / where is the time
python tools\turncost.py console\runs\latest.log [--compare A B]
python tools\hostprof.py console\runs\latest.log      # needs TOL_SAMPLE_HOST=1
python tools\sample_profile.py console\runs\latest.log
```

Probes worth using (all default-off): `TOL_TRACE_GSPRESENT`, `TOL_TRACE_GSDRAWS`, `TOL_TRACE_TEXUPD`,
`TOL_TRACE_TEX0W`, `TOL_TRACE_PRIM`, `TOL_GFX_DUMP_TEXTURES`, `TOL_DUMP_VRAM_DRAWS`, `TOL_TRACE_FILEIO`,
`TOL_TRACE_PC=<addr,...>`, `TOL_TRACE_CALL=<addr,...>`, `TOL_TRACE_PARK`, `TOL_TRACE_IPU`,
`TOL_TRACE_IPU_DMA`, `TOL_SAMPLE_HOST=1`.
Diagnostics that change behaviour, use deliberately: `TOL_DISPLAY_RETARGET=1` (old page heuristic),
`TOL_GFX_PRESENT_FROM_MEMORY=1`, `TOL_NO_FIBER_PREEMPT=1`, `TOL_EE_CYCLE_SCALE=<n>`.

Reference tooling: Ghidra MCP (`ghydra_instances_use 8192` → `SLUS_212.01`); `config/map.csv` for
address→function (label rows such as `caseD_*` are not functions). Skills: `/console-backend`,
`/console-graphics`, `/console-reverse`, `/console-tester`, plus the `ps2-recomp` skill's `resources/`
(`12-pcsx2-mcp-playbook.md`, `09-ps2tek.md`, `db-registers.md`, `db-syscalls.md`).

## 6. Rules that cost a session each to learn

1. Never clean the build; never delete `build/tol2`. Incremental only.
2. Do not edit `thirdparty/PS2Recomp/ps2xRuntime/include/*.h` (13.5k-TU rebuild). `.cpp` edits are cheap.
3. `data/` and `logs/` are gitignored; commit checkpoints with `git -C thirdparty/PS2Recomp` first.
4. Restoring files from a backup keeps the old mtime, so `ninja` says "no work to do" — touch them.
5. `[turncost]` `presents` is the presenter loop rate (~500/s), **not** FPS. FPS = 60 × g/s.
6. A guest-PC profile cannot find host hotspots (the generated code stores `ctx->pc` per instruction); use
   `TOL_SAMPLE_HOST` and read the **host** RIP.
7. Run-to-run variance is large. Compare three same-length runs, not two.
8. Before blaming the guest, check the presenter: the wrong-VRAM-page bug looked exactly like missing art.
