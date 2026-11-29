# Session 211 handover — the card binds a PSMT4 descriptor; it needs the runtime PSMT8 one

**Mission:** make the startup cards render. The blocker is now a single, measured fact: **the port binds the
ELF's static A+D TEX0 (PSMT4, `tbw=4`) for the card, while the reference binds a runtime-constructed PSMT8
(`tbw=8`, `psm=19`) descriptor.** Fix that descriptor, then verify the cards, the logos and the movie.

Read first: this file, then `ps2_project_state.md` §Session 209 and §Session 210, then
`docs/session-210-handover.md` (tools, commands, and the eight rules — they still apply verbatim).

---

## 1. The measurement that closed the previous question

26 s run, `TOL_VU0_SEED=logs/ref199/vu0mem.bin`, `TOL_TRACE_GSDRAWS=1`. Only **17 draw classes** are submitted,
and exactly **two** sample the card texture page:

```
cl=5 frame=12  fbp=224 tme=1  tbp0=14976  tbw=4  psm=20  tcc=1  cbp=14960   ← PSMT4
cl=7 frame=49  fbp=224 tme=1  tbp0=14976  tbw=1  psm=20  tcc=1  cbp=14960   ← PSMT4
```

**`psm=19` (PSMT8) is emitted zero times in the whole run.** The reference card binds
`tbp0=14976 tbw=8 psm=19` (session 199.3), i.e. 512-wide PSMT8.

Decoding the ELF constant the session-210 work located (`0x20074E05E1413A80`):

| field | bits | value |
|---|---|---|
| TBP0 | 0–13 | 14976 |
| TBW | 14–19 | **4** |
| PSM | 20–25 | **20 = PSMT4** |
| CBP | 51–62 | 14960 |

So the port binds the static record from the ELF exactly. The reference's *runtime-built* PSMT8 descriptor is
never produced here. That is why the full-panel draw can never appear, and why a perfect art upload would still
look wrong (`tbw=4` PSMT4 cannot address a 512-wide PSMT8 page).

Mechanism, already written up in session 205.10: `FUN_001593A0`'s sentinel branch emits **RDRAM pointers**
(`desc[0..2] = 0x015E_xxxx` / `0x015C_xxxx`) where TEX0 words belong; those pointers decode to
plausible-but-wrong TEX0s (`tbw=4/1`, `psm=20`). The static constant is what survives when that branch fails.

## 2. What is ruled out (do not re-investigate)

- **Presentation** — measured three ways in one build: page 0 via local memory **3.67 %** non-black, page 224
  via local memory (`TOL_PREFER_FRAME_SOURCE=1`) **3.57 %**, page 224 via its **GPU surface** **3.14 %**. The
  presenter now picks a surface-backed draw frame (`[gspresent] page 0 has no surface -> draw frame 224 (fbw 8)
  holds it`) and the native path is admitted (`native? surface=1 undefined=0 scale=2/2 pendingUpload=1
  patches=0 origin=0,0 halfHeight=0`). None of it changed the picture.
- **Local memory is empty during the card phase**: `[texupd]` now prints it — `localmem=0/262144 bytes` for the
  framebuffer page at frame 12, `952/16384` for the card page. It only fills at frame 84/85, which is exactly
  when the picture starts appearing. Any judgement based on `visible=` alone was measuring this, not the upload.
- **The uploader and transfers** — byte-exact in VRAM (session 210), TEX0 source identical, `missing functions 0`.
- **The draw submit path** — 17 classes are submitted; the card's two draws are there. Nothing is dropped.
- **VU0 transform** — with the seed the card draw is byte-identical to session 199.15
  (`cl=7 … tbw=1 psm=20 … v0=(1875.5,1958.5) v1=(1875.5,1990.5) written=[82,133..117,168]`).

Note the 35×35 patch at 25 % alpha (`rgba0=128,128,128,32`) is the `cl=7` sprite and is *correct*; the missing
thing is the panel, which in the reference is a different binding entirely.

## 3. Plan

**Step 1 — dump the descriptor at the draw.** At `cl=5`/`cl=7` on the port, print the three descriptor words
`desc[0], desc[1], desc[2]` (the sentinel branch reads `*(desc[0]+4)`, `*(desc[0]+0)`, `*(desc[0]+8)`) and the
TEX0 the binder should build. Confirm they are pointers (`0x015E_xxxx`) rather than TEX0 words, as 205.10 read.

**Step 2 — reference ground truth.** In PCSX2 at the same card draw, read the same three words and the latched
TEX0. Expected: `tbp0=14976 tbw=8 psm=19 cbp=14960` (`0x00074E0665323A80`-shaped). Use `tools/ps2dbg.py
pause|bp|read` on a breakpoint at the card draw; `tools/pcsx2_trace.py` for the timeline. Keep the PCSX2 window
focused — it auto-pauses when minimised.

**Step 3 — classify.** Is the branch reading a descriptor that the *guest* filled with pointers (i.e. our
garbage-in is upstream), or is it mis-reading a legitimate descriptor (binder bug)? Session 205.10's
`[texdesc] texPtr=0x015BF1E4 +0=015EA460 +4=015EA530 +8=015C4890` is the evidence to start from — all three are
RDRAM pointers, so the descriptor is being filled with pointers by the code that builds it, not by the binder.

**Step 4 — fix with the right tool.** Prefer a game override in `src/runtime/tol_overrides.cpp` over a runtime
`.cpp` change if the defect is one call site; a GS-layer change only if the binder itself mis-decodes. Verify by
`psm=19` appearing in `[gsdraw]` with `tbw=8`, then by a window capture at the card phase (target: the
reference's ~80 % white panel, not the current 3 %).

**Step 5 — after the cards:** the movie (IPU feed, session 207.12/207.13 is the closest working state) and then
the title.

## 4. Commands (unchanged from the session-210 handover)

```powershell
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >NUL 2>&1 && ninja -C build/tol2 tol'

python .opencode\skills\console-tester\run.py boot --runner build\tol2\src\runtime\tol.exe `
  --elf data\CD\SLUS_212.01 --seconds 26 --arg=--gs=sdlgpu `
  --cwd "D:\Personal\C++\tales-of-legendia-ps2recomp" --out console\runs --tail-chars 200

powershell -NoProfile -ExecutionPolicy Bypass -File tools\printwin.ps1 -Base "$PWD\logs\x\f20" -Title "TOLRecomp"
python tools\png_probe.py logs\x\f20.png 48 20
```

Probes for this task: `TOL_TRACE_GSDRAWS`, `TOL_TRACE_TEX0W`, `TOL_TRACE_TEXBIND`, `TOL_TRACE_PRIM`,
`TOL_TRACE_TEXUPD`, `TOL_TRACE_GSPRESENT`, `TOL_GFX_DUMP_TEXTURES`, `TOL_DUMP_VRAM_DRAWS`.
**`TOL_VU0_SEED=logs/ref199/vu0mem.bin` is mandatory for any card judgement** — without it the transform is
wrong and the patch moves.

## 5. Uncommitted work in the tree from session 210 (keep, they are part of the fix chain)

- `retarget` now honours the guest only when the scanout page has a surface *that holds pixels*, and otherwise
  presents a draw frame owning a full-size surface (rejects narrow strides, non-colour PSMs, texture-sized
  surfaces).
- the native present path looks surfaces up by base as well as PSM, and no longer refuses on `needsUpload`
  (that flag means "local memory holds pixels the texture lacks"; here it is empty, so uploading would erase
  the frame). `cpuPatches` is still required to be empty.
- `[texupd]` reports `localmem=<nonzero>/<bytes>` so empty VRAM can never again be mistaken for a failed upload.
