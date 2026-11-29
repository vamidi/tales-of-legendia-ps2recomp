# Session 212 handover — the three cards render bright; now centre them, then the movie

**Mission:** make the three startup cards land centred at full fade (they are already bright and correct),
verify all three, then test the movie.

Read this, then `ps2_project_state.md` §Session 211 (211.1–211.11), which holds every measurement.

---

## 1. What is already done (do not re-investigate)

| item | status |
|---|---|
| **Card data loads** | `TOL_CARD_INIT_FIX` (default on, `=0` disables) writes `0x014E29E0` into `node+0x18` at `0x00204240` when it is 0. The node's vtable slot-8 init (`FUN_00204200`) never runs in the port. Commit `43ded0b`. |
| **PSMT8 512x512 binds** | `[texbind] tbp0=14976 psm=19 tbw=8 tw=9 th=9`, art+palette (256x256 + 16x16) upload every frame, `[texupd] visible=262144/262144`. |
| **All three cards bright** | `TOL_CARD_ALPHA` (default on) clamps the panel's vertices to alpha 0x80 in `GS::vertexKick`. Composited card = `rgb(224,224,224)` = the reference's exact 0xE0. Verified: namco `logs/verify2/frame_000036.png`, MelFes `frame_000040.png`, Sofdec+ADX `frame_000045.png`. |
| **Fade thread** | Healthy. `TOL_TRACE_FADEYIELD`: 27 steps `0.04 -> 1.000`, ~14 ms each (380 ms, the reference's timing), then the 90-step hold at 1.000. **No scheduling fix needed.** |
| **`scratchpad+0x1260`** | NOT the geometry: `FUN_0015f740` -> `FUN_001533b0` copies a static 0x80-byte A+D header template from the ELF at `0x003890c0`. `+0x12e0` is the texture descriptor (`FUN_00159320`). |
| Ruled out | presentation page selection (three ways, session 210), uploads (byte-exact), the binder (`FUN_001593a0` gets the same descriptor on both sides), the fade loop. |

## 2. The one remaining defect: placement

Panel draw (`[card]`, `TOL_TRACE_CARD=1`): `v0=(1619.5,1734.5) v1=(2131.5,1734.5) v2=(1619.5,2246.5)`,
XYOFFSET (1792,1824), alpha **0x20** — while `sprite+0x5C` is **1.000** during the hold. Screen
`(-172.5,-89.5)..(339.5,422.5)`; white area `0..339 x 1..422` GS. The reference's card white is
`~53..448 x 45..425` GS (centred, 395x380). Scales differ (0.86x wide, 1.11x tall) → not a translation.

So the drawn vertices (position **and** alpha) do not follow the live sprite object. They are baked
somewhere between the object and `FUN_00160040`'s packet build and re-used.

## 3. Next steps, in order

1. **Find where the drawn vertex/colour words are written.** `FUN_00160040` copies 0x90 bytes from
   `scratchpad+0x1260` (static template) and then `FUN_001593a0(+0x12e0, cursor)` emits the texture
   records; the vertex records come from elsewhere. Candidate: the VU1-side buffer at RDRAM
   `0x01d00000` (the guest writes VU1 packets there; `FUN_001534e0` returns the cursor).
   Break on writes into `+0x1260+` **outside** 0x00..0x7f during the card; watch `0x01d00000..0x01d01000`.
2. **Dump the card sprite object** (`node+0x20`): `+0x40..+0x4C` (position), `+0x50/+0x54/+0x58` (scale,
   set to 1.0 by `FUN_00204240`), `+0x5C` (opacity, 0..1). Compare with the drawn vertices. If the drawn
   values never change while these do, the setter is not re-run.
3. **Re-bake** = call that setter (or copy the live fields) immediately before `FUN_00160040`'s build, per
   frame. Preferred tool: a game override in `src/runtime/tol_overrides.cpp` on the sprite submit
   (`0x239D00` / the `FUN_00160040` caller), not a GS-side offset.
4. Verify: `TOL_TRACE_CARD=1` should show alpha 0x80 and the panel at the centred rect in the same frame;
   capture the three cards and compare with `logs/ref/refcard_6.png` / `refcard_9.png`.
5. Only then the movie.

## 4. Commands (copy exactly)

```powershell
# build — incremental, never clean
cmd /c '"C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >NUL 2>&1 && ninja -C build/tol2 tol'

# run + composed-frame screenshots (the ONLY reliable capture path; printwin is stale, memory present is black)
$env:TOL_VU0_SEED="logs/ref199/vu0mem.bin"      # mandatory for any card judgement
$env:TOL_GFX_SCREENSHOT_DIR="logs\x"; $env:TOL_GFX_SCREENSHOT_EVERY="1"
C:\Python3\python.exe .opencode\skills\console-tester\run.py boot --runner build\tol2\src\runtime\tol.exe `
  --elf data\CD\SLUS_212.01 --seconds 50 --arg=--gs=sdlgpu `
  --cwd "D:\Personal\C++\tales-of-legendia-ps2recomp" --out console\runs --tail-chars 80
# note: `--arg=--gs=sdlgpu` (the = matters); python is C:\Python3\python.exe (not on PATH)

# card frames appear around composed frame 36 (namco), 40 (MelFes), 45 (Sofdec+ADX) at ~2 fps
Select-String -Path console\runs\latest.log -Pattern 'cardinit|card\] alpha clamp|texbind.*psm=19'
```

Probes: `TOL_TRACE_CARD`, `TOL_CARD_ALPHA=0`, `TOL_TRACE_FADEYIELD`, `TOL_DUMP_SPR=<addr>:<len>@<pc>`
(scratchpad), `TOL_DUMP_A0`/`TOL_DUMP_MEM` (RDRAM), `TOL_TRACE_GSDRAWS`, `TOL_TRACE_TEXBIND`,
`TOL_TRACE_TEXUPD`, `TOL_GFX_SCREENSHOT_EVERY`.

Reference (PCSX2 DebugServer, port 21512): `tools/ps2dbg.py`, `tools/ref_struct.py`, `tools/ref_memwatch.py`,
`tools/ref_texdesc.py`, `tools/ref_packet.py`, `tools/ref_ad_regs.py`, `tools/ps2search.py`,
`tools/pcsx2_trace.py`; `.gs` dumps: `tools/gsdump.py`, `tools/gifparse.py` (its register map is wrong for
0x07/0x14 — use `tools/ref_ad_regs.py`'s map).

## 5. Rules that cost a session each

1. Never clean the build; never delete `build/tol2`.
2. Do not edit `thirdparty/PS2Recomp/ps2xRuntime/include/*.h` (13.5k-TU rebuild). `.cpp` edits are cheap
   (one TU + link, ~1 min). Commit the submodule first (`git -C thirdparty/PS2Recomp commit`), then the parent.
3. `data/`, `logs/` are gitignored; corpus is `data/output_dense`.
4. Two `replaceFunction` installs on one address leave only the last active — `0x15231C` is wrapped by
   `orderYieldProbe`, which is why `fadeYieldSample` is now called from there (§211.9).
5. `printwin.ps1` returns a stale GDI surface for the SDL window; `TOL_GFX_PRESENT_FROM_MEMORY` is black.
   Only `TOL_GFX_SCREENSHOT_DIR` + the composed path gives trustworthy pixels.
6. Run-to-run variance is large (~2 fps either way); compare same-length runs.
