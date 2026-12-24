# Tales of Legendia PS2recomp

A recompilation of the Tales of Legendia game on the PS2

### What is this project?

A native PC port of *Tales of Legendia* (PS2, SLUS-212.01) built by **static recompilation**
(PS2Recomp) of the game's Emotion Engine ELF into x86-64 C++, plus a hand-written runtime that
implements the PS2 subsystems the game talks to (memory, GS/GIF, VU0/VU1, IPU, IOP, SIF/RPC, CD/DVCI,
audio, pads). There is no emulator loop: the guest MIPS runs as recompiled native code.

The port boots the retail disc, shows "NOW LOADING", plays the three startup logo cards
(namco, Project "MelFes", Sofdec + ADX), presents the opening movie, reaches the PRESS START
title and the in-game New Game menu, and accepts scripted/host controller input through the
game's own pad updater. Confirming New Game now starts the field transition: the field loader
runs (channel 6), the scene-tree update fires, and the field's VIF1 draw chains (4.1–6.6 MB)
begin submitting to the GS. The current milestone is finishing that field transition: the
field phase is very slow (VIF1/GS/VU1 processing, ~1 fps) and its rendered output still has
wrong/partial geometry, and one timing-dependent variant misses the New Game confirm.
Progress, measurements and the next step are in [`PS2_PROJECT_STATE.md`](PS2_PROJECT_STATE.md).

### Requirements

* Windows 10/11 x64 (MSVC 2022/2026 + CMake 3.16+ + Ninja; Conan for the dependencies)
* Your own lawfully obtained copy of the PS2 disc, with the main ELF at `data/CD/SLUS_212.01`
  (the repository never ships game data)
* A locally captured PS2 reference for the VU0 transform seed (see *How to use it*)

### How to use it

Configure and build incrementally (never clean the build tree):

```powershell
cmake -S . -B build/tol2 -G Ninja
ninja -C build/tol2 tol
```

Run the port with the SDL GPU backend and the VU0 reference seed:

```powershell
$env:TOL_VU0_SEED="logs/ref199/vu0mem.bin"   # locally captured 4 KiB VU0 data memory
build\tol2\src\runtime\tol.exe data\CD\SLUS_212.01 --gs=sdlgpu
```

`TOL_VU0_SEED` supplies VU0 data memory, which this build does not load itself (see
`PS2_PROJECT_STATE.md` §199.15). It is a local reference capture, not a shipped file.

The window is 16:9 (the mainstream widescreen shape); set the Aspect ratio in the F1 menu to change it.

The only trustworthy screenshot path is the composed frame writer:

```powershell
$env:TOL_GFX_SCREENSHOT_DIR="logs\shots"
$env:TOL_GFX_SCREENSHOT_EVERY="1"
```

The opening movie can be decoded on the host and presented over the (non-working) guest CRI/VDEC path. It is
**on by default** - the guest's own playback never completes in this port, so without it the intro shows only
the guest's first partial frames:

```powershell
$env:TOL_HOST_MOVIE="0"        # opt out: guest path only
```

It starts where the game starts it: right after the three startup logo cards, when the movie-phase loader node
is built (object `0x63D890` gets vtable `0x3D47D0`), so the cards play normally first.
`TOL_HOST_MOVIE_NOW=1` starts it immediately (presentation test), `TOL_HOST_MOVIE_EARLY=1` starts it at the
earlier `MOVIE.MBS` open (during boot, covers the cards), and `TOL_HOST_MOVIE_FILE` overrides the archive.
Decoding runs on a wall-clock worker thread and the
movie is presented through a dedicated backend path that takes no guest GS state, at ~60 presents/s; the
guest's invisible GPU draw work is skipped while the film is on screen. `TOL_PRESENT_RATE=1` prints the
measured presents/s and per-stage times, `TOL_GS_HOLD=1` prints long backend lock holds. Default off — the guest renderer is untouched.

Diagnostics (`TOL_TRACE_CARD`, `TOL_TRACE_CARDSPR`, `TOL_TRACE_IPU`, `TOL_TRACE_FADEYIELD`, …) and
the reference PCSX2 probes under `tools/` are documented in `PS2_PROJECT_STATE.md`.

Current New Game / field-loading diagnostics:

- `TOL_WATCHDOG=1` reports the stuck guest context (`pc/ra/sp`), a stack window and the last
  inter-function transfers when the EE cycle counter stops advancing.
- `TOL_TRACE_VIF1CHAIN=1` logs large VIF1 DMA chains and per-packet `processVIF1Data` timing
  (`msUnpack` / `msDirect` / `msMscal`, progress, and slow commands).
- `TOL_TRACE_ALIAS=1` logs entries into the direct-call return-repair alias wrappers
  (`0x1EE600`, `0x1EE810`, `0x1981E8`).
- Scripted input is driven with `TOL_PAD_SCRIPT=<path>` (long holds for timing robustness, e.g.
  `logs/s222/robust_ng.txt`); `TOL_PAD_SCRIPT_VERBOSE=1` logs each press with its guest frame.

Do not publish `data`, `out` or `tools\.build`. They may contain user inputs,
extracted game files or generated derivatives.


*Status as of **Session 222** (2026-12-24). If `PS2_PROJECT_STATE.md` has a higher session number, this table is stale.*

| Milestone | Status | Note |
|-----------|--------|------|
| Boot chain - SIF/RPC, IOP modules, all six MBS archives mount | Working | Syscalls and stubs implemented; no I/O stall |
| First rendered frame ("NOW LOADING") | Verified | Confirmed from a framebuffer dump, not just a counter |
| Startup logo cards (namco / MelFes / Sofdec + ADX) | Verified | Centred geometry and fade; macro-mode vlqi/vsqi VU0 data-memory fixes hold |
| Opening movie | Working | Host-decoded presentation path on by default; guest CRI/VDEC path remains incomplete |
| PRESS START title screen | Verified | Title logo / water background / PRESS START render |
| In-game New Game menu | Verified | Menu renders and navigates with the pad input bridge (`features/input/pad_input_bridge`) |
| New Game confirm -> field transition | Partial | `missing_target: 0`; field loader starts, scene-tree update fires, field VIF1 chains submit. One timing variant misses the confirm (black idle); the successful variant is ~1 fps and stalls inside a 6.6 MB VIF1 packet |
| Field rendering / gameplay | Not yet | Field packets dominated by `msDirect` (GS) and `msMscal` (VU1); output currently magenta/black with a diagonal-line artifact |
| Build speed | Slow | Incremental Ninja builds are fast; a full rebuild is very long |
| Overall | In progress | Evidence, history and next steps: [`PS2_PROJECT_STATE.md`](PS2_PROJECT_STATE.md) |

### Legal notice

This project is an interoperability-oriented source project and is not legal
advice. It is not affiliated with or endorsed by Namco, Sony, or any other rightsholder. 
All trademarks and copyrighted game material belong to their respective owners.
This repository and its Releases must not contain or redistribute game ISOs, encrypted or ELF files, extracted game files, game audio, video, textures, models, fonts, save data, savestates, generated AOT source,
objects or executables incorporating game-derived code. Users must provide
their own lawfully obtained inputs and create private derivatives locally.
Owning a copy does not automatically grant redistribution rights.
The original launcher, preparation and update code in this directory is
licensed under the included MIT License. The included PS2Recomp snapshot is a
project-specific modified version distributed under its MIT License; its
license and notices must remain intact.
The generated `out` directory is private and must not be uploaded without a
separate rights review. See `LEGAL.md` for the canonical scope.


---

## Documents

| | |
|---|---|
| [01 — Overview](docs/01-overview.md) | the disc in one screen, the six answers |
| [02 — The disc and the volume](docs/02-disc-and-volume.md) | single layer from the volume, 37 files, sector accounting |
| [03 — Containers](docs/03-containers.md) | `AFS`, the `MBS` tables, the `CPS` envelope, CRI's return |
| [04 — The executables](docs/04-executable.md) | the ELF, the compiler stamp, the I/O processor side |
| [05 — The block codec on this disc](docs/05-block-codec.md) | the census, the engine, and the two things missing from it |
| [06 — Decoder lineage](docs/06-decoder-lineage.md) | **the headline**: the measurement and its controls |
| [07 — Media and the disc budget](docs/07-media-and-budget.md) | video, ADX, AHX, MIDI, and where 4.08 GB went |
| [08 — `CDVD.000`](docs/08-cdvd000.md) | the gigabyte that is not padding |
| [09 — Leftovers](docs/09-leftovers.md) | the archaeology, in full |
| [99 — Open questions](docs/99-open-questions.md) | twelve, each with its measurement |

## Reports

Committed output of every tool run: [`reports/`](reports/) — volume descriptors
and file listing, the sector map, the `AFS` census and the full `CPS` decode
census, the ring-site scan across all eighteen executables, the decoder
disassembly, the prefix scans with all four controls, the reference decoder's
negative test with its positive control, the whole-image signature sweep, the
`CDVD.000` profile and census, the disc budget, the media census, and the
executable's string sweep.

## Tools

Python 3, standard library only, one file per job: [`tools/`](tools/) — see
[`tools/README.md`](tools/README.md).

`tales_block.py` is copied from
[tales-blockcodec-doc](https://github.com/vs-sr-dev/tales-blockcodec-doc)
without a single edit — md5 **`e2dcd6b8dc717b84f67bf8a46568298c`**, identical to
the corpus copy and to *Tales of Rebirth*'s. It is committed here even though it
finds nothing on this disc, because the test it fails is a result and a test only
counts if the instrument is the same one that succeeded elsewhere.
`iso9660.py`, `ps2elf.py`, `dismips.py`, `prefix_scan.py` and `sector_map.py` are
copied from
[ps2-talesofrebirth-doc](https://github.com/vs-sr-dev/ps2-talesofrebirth-doc)
unchanged; `ring_sites.py` gained one flag, `--imm`, and its default is still the
corpus's 4078/4079.

## Related

* [tales-blockcodec-doc](https://github.com/vs-sr-dev/tales-blockcodec-doc) — the
  shared codec specification and lineage, across nine builds and five platforms
* [ps2-talesofrebirth-doc](https://github.com/vs-sr-dev/ps2-talesofrebirth-doc) — 2004, eight months earlier
* [keitai-talesoftactics-doc](https://github.com/vs-sr-dev/keitai-talesoftactics-doc) — 2004 i-appli, the negative
* [gc-talesofsymphonia-doc](https://github.com/vs-sr-dev/gc-talesofsymphonia-doc) — 2003 GameCube + 2004 PlayStation 2
* [ps2-talesofdestiny2-doc](https://github.com/vs-sr-dev/ps2-talesofdestiny2-doc) — 2002, `FILE.FPB` and `SCPK`
* [ps1-talesofeternia-doc](https://github.com/vs-sr-dev/ps1-talesofeternia-doc) — 2000
* [ps1-talesofdestiny-doc](https://github.com/vs-sr-dev/ps1-talesofdestiny-doc) — 1997
* [snes-talesofphantasia-doc](https://github.com/vs-sr-dev/snes-talesofphantasia-doc) — 1995 + GBA 2003
* [android-talesofcrestoria-doc](https://github.com/vs-sr-dev/android-talesofcrestoria-doc) — 2020

## Licence

Tools under [MIT](LICENSE). Documentation and reports under
[CC BY 4.0](LICENSE-DOCS).

*Tales of Legendia* is a trademark of BANDAI NAMCO Entertainment. This project is
unaffiliated with and unendorsed by Bandai Namco, Namco Tales Studio, CRI
Middleware, KORG or Sony Interactive Entertainment.
