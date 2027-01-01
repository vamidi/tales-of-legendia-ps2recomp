# Native CRI audio (music and voices)

Status: implemented 2026-12-31 (session 232). This ports Tales of the Abyss's native CRI audio path
(`src/cri_audio`, `docs/findings/013-sound-adx.md`) to Tales of Legendia. The game's own ADXT still
decodes ADX/AHX on the EE; only PS2RNA's IOP transport and CRI_ADX_Driver's mixer leave the emulated IOP.
**All native audio/IOP/SPU2 paths are opt-in and off by default**, so a default build leaves rendering
and the existing IOP behavior unchanged. Enable only the paths you need with the environment variables
below.

## What runs

| Layer | Tales of Legendia (SLUS_212.01) | Where |
| --- | --- | --- |
| PS2RNA `ExecServer` | `0x001b43e0` | overridden: ring SJ -> host FIFOs |
| PS2RNA `GetNumData` / `GetNumRoom` | `0x001b41c0` / `0x001b4158` | overridden: host mirror accounting |
| PS2RNA `SetTransSw` | `0x001b3f30` | overridden: transfer switch / stopped flag |
| Voice table | `16 x 0x64` bytes at `0x003b0550` | `src/cri_audio/cri_engine.h` |
| Ring SJ (SJRBF) | `+0x0c` data, `+0x10` room, `+0x14/+0x18` lane positions, `+0x1c` buffer, `+0x20` size, `+0x24` extra; vtable `+0x18` = `0x001b52f8` (GetChunk) | `cri_engine.cpp` |
| Volume table | 961 u32 at `0x003ad160` (0.1 dB attenuation -> 0..256) | `cri_engine.cpp` |
| Mixer arithmetic | pan/balance tables, slot scale, rate converter, 256-sample mix pass | `src/cri_audio/cri_mixer.{h,cpp}` |
| HD upsampling | 32-tap Kaiser sinc for sub-48 kHz voices (24 kHz / 22.05 kHz), wide mix with saturation after scale | `src/cri_audio/adx_hd_upsampler.h`, `cri_engine.cpp` |
| Movie audio | Sofdec SFD demuxer (audio stream 0xC0) + CRI ADX decoder from `MOVIE.AFS` member 0, mixed while `hostMovieActive` | `src/cri_audio/movie_audio.{h,cpp}` |

Voice field offsets used by the engine (PS2RNA Ver 1.26, verified in Ghidra):

- `+0x00` active, `+0x04` channels, `+0x18`/`+0x1c` ring SJs
- `+0x2c` mirror bytes (`0x4000`), `+0x30` play switch, `+0x34` sample rate
- `+0x3c` volume (0.1 dB, 0..-999), `+0x44`/`+0x48` pan per channel
- `+0x5c` transfer switch, `+0x5d` stopped, `+0x5f` clear request (cached in `+0x5e`)

`SetOutBalance` in PS2RNA 1.26 writes the pan array (`+0x44`) and the balance cache (`+0x60`); the DTX
command builder (`0x001b3150`) sends volume, channel count, rate, play, clear and the pan array, but no
separate balance field. The native mixer therefore applies pan with balance `0` (neutral), matching what
the real driver receives.

The pure CRI mix is added (saturated) into `ps2_native_iop`'s 48 kHz stereo raylib stream, so it shares
the port's audio device, menu volume and pause handling.

## Environment

| Variable | Meaning |
| --- | --- |
| `TOL_CRI_AUDIO` | `native` / `1` enables the host CRI mixer and PS2RNA overrides; unset / `off` / `0` / `cri` leaves CRI's own path unchanged (**default off**) |
| `TOL_CRI_RESAMPLE` | `sinc` (default when CRI native is enabled): 32-tap sinc upsampler for voices below 48 kHz; `off` / `linear`: the driver's midpoint/linear converter |
| `TOL_MOVIE_AUDIO` | `1` / `native`: decode `MOVIE.AFS` member 0 on a worker thread and mix the opening film's audio while `hostMovieActive` (**default off**) |
| `TOL_KORG_BRIDGE` | `1` / `native`: enable the IOP→EE SIF RPC bridge, let KORG functions 0x0/0x11/0x3C run instead of the old zero-reply short-circuits, and use the IOP/SPU2 DMA-interrupt timing fix needed by them (**default off**) |
| `TOL_CRI_AUDIO_DUMP=<file.wav>` | when CRI native is enabled, writes the pure CRI mix (48 kHz stereo s16) to a WAV |
| `PS2X_AUDIO_DUMP=<file.raw>` | existing raw dump; includes the mixed host audio when any host audio path is enabled |

With all three opt-in variables unset, `tol::cri_audio::install` returns without touching PS2RNA, the
game's Sound Kit registration wrapper is not installed, KORG keeps its short-circuits, and the IOP/SPU2
scheduler behaves as before. `tol_audio.exe` is an optional separate target (`ninja -C build/tol2 tol_audio`,
excluded from the default build) so audio can be tested without replacing `tol.exe`.

## Verification

All paths are opt-in, so a default build (all env vars unset) runs the pre-existing audio/IOP/SPU2
behavior and logs nothing from these modules. Verified with:

- `src/cri_audio/cri_audio_selftest.cpp` (standalone, no emulator): 48 kHz mono pass, 24 kHz 1:2 midpoint
  conversion, stereo hard-left/hard-right pan, transfer-switch/clear handling, mixer scale and
  saturation, HD upsampler output/input counts against the driver converter (24 kHz and 22.05 kHz),
  wide-mix equivalence/saturation and 24 kHz constant through the sinc window ->
  `cri_audio_selftest: PASS`.
- Syntax-only clang-cl checks of `cri_audio.cpp`, `application.cpp` and `ps2_native_iop.cpp`.
- Movie audio standalone test (`movie_audio_selftest.cpp`): decodes `MOVIE.AFS` member 0 to 5,113,872 frames
  at 48 kHz stereo (106.5 s), first second non-silent; in the port a fast host-movie run's raw dump went
  0 -> 342,999 non-zero samples (peak 28,588) once the movie was active.
- On the first playing voice and first non-zero mix the engine prints one `[cri-audio] ...` line so an
  in-game run can confirm the path without a dump.
- `tol_audio.exe` (the separate target built with `ninja -C build/tol2 tol_audio`) with all opt-in env
  vars unset: no `[cri-audio]`, `[movie-audio]`, `[iop] RPC`, KORG bridge or interrupt-scheduler changes
  run; the loader/turncost output matches the normal rendering build.
- `tol_audio.exe` with `TOL_KORG_BRIDGE=1` (25 s): KORG functions 0x0, 0x0A, 0x3C and 0x36 complete
  (12 RPC replies, 1 fn 0x3C, 0 timeouts); the interrupt delivery on `CpuResumeIntr` fix keeps the
  Sound Kit thread from starving the SPU2 DMA line-36 callback.
- `tol_audio.exe` with `TOL_CRI_AUDIO=native` and `TOL_MOVIE_AUDIO=1`: the CRI mix WAV and raw dump are
  written, the opening film's ADX decodes to 5,113,872 frames, and the host mix callback is installed.

Standalone build:

```powershell
clang-cl /nologo /std:c++20 /EHsc /O2 /Fe:cri_audio_selftest.exe ^
    src/cri_audio/cri_audio_selftest.cpp src/cri_audio/cri_engine.cpp src/cri_audio/cri_mixer.cpp
```

## Still open

- KORGIVAG/Sound Kit sequenced music and sound effects are now reachable with `TOL_KORG_BRIDGE=1`: the
  game's own `sceSifRegisterRpc` (0x00118900) wrapper records the Sound Kit server (sid 0x90000302,
  handler 0x2188c0, buffer 0x4ab000), LLE `sifBindRpc`/`sifCallRpc` queue IOP→EE calls to the runtime's
  EE handler invocation path, and `NativeIop::call` services them while KORG waits. Verified with
  `TOL_KORG_BRIDGE=1`: KORG functions 0x0, 0x0A, 0x3C and 0x36 complete (0x3C pulls its 0x8000-byte
  stream headers from the EE ring with no timeouts), while default (unset) still uses the old
  short-circuits. Full in-game music/SE verification and whether the started IxAudio thread should be
  disabled while KORG owns SPU2 are still open.
- The CRI mix is added after the LLE SPU2. Routing it through SPU2 core 0's AutoDMA input (as ToA does)
  would also apply the game's SPU2 volume/mix settings, but the saved SPU2 trace shows no core 0
  MMIX/BVOL writes (the IxAudio RPCs are short-circuited), so that route would currently be silent.
  It can be revisited once the IxAudio/KORG setup path runs.
- Movie (Sofdec) audio is implemented and verified standalone/in the host-movie path; it uses the same
  decoded stream as the host video but runs as its own module and does not touch rendering code.
