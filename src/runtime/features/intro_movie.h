#pragma once

// =====================================================================================================
// FEATURE: Opening movie (the intro film after the logos)
// =====================================================================================================
//
// Game stage
// ----------
// After the three logo cards the boot loader builds the movie-phase node (guest object 0x0063D890
// with vtable 0x003D47D0, update 0x00206310) and the opening movie plays from MOVIE.AFS member 0
// (data/CD/AFS/MOVIE.AFS). After the film the loader goes on to the title screen.
//
// Why the host decodes it
// -----------------------
// The game drives the PS2 IPU / CRI Sofdec stream directly instead of through sceMpeg, and in this
// port the guest CRI/VDEC path never completes a picture (see PS2_PROJECT_STATE sessions 212-216).
// The runtime already links FFmpeg, so this feature decodes the film on a host worker thread and
// publishes RGBA frames to the SDL-GPU backend (tol_host_movie::publish / present in
// sdlgpu_backend.cpp). It is decode-only and never modifies guest state: while the film is on
// screen the runtime's present hook presents the host frame instead of the guest GS image.
// (The guest decoder probes/fixes for the movie stage stay in tol_overrides.cpp; this module owns
// the host playback path and the per-VBlank movie pump.)
//
// Timeline / triggers
// -------------------
//   Default: the host worker waits until movieLoaderBuilt is set (the movie-phase node exists,
//            right after the logo cards), then holds for TOL_BOOT_LOADING_MS so the guest can draw
//            its own "NOW LOADING" card first, then starts decoding.
//   TOL_HOST_MOVIE_NOW=1      Start immediately (test).
//   TOL_HOST_MOVIE_EARLY=1    Start when MOVIE.MBS is first opened (old trigger, before the cards).
//   TOL_HOST_MOVIE=0          Turn host playback off (default is on; the guest path then runs).
//   TOL_HOST_MOVIE_FILE=path  Movie container to decode (default data/CD/AFS/MOVIE.AFS).
//   TOL_HOST_MOVIE_SPEED=n    Playback speed multiplier (default 1.0).
//   TOL_BOOT_LOADING_MS=n     Hold after the movie node is built (default 6000 ms; 0 = start at once).
//   TOL_TRACE_MOVIE_CLOCK=1   Print wall/content time, guest VBlank, IPU command count, frames.
//
// Guest movie pump
// ----------------
// installMovieFramePump (below) also drives the guest movie update from the scheduler's per-VBlank
// hook, because the guest's own vblank event stubs only fire twice in the port:
//   TOL_MOVIE_PUMP_FRAME=1  Queue the movie update 0x00264AE8 every other VBlank.
//   TOL_MOVIE_NODE_FRAME=1  Alternately queue the reference movie-phase node 0x00206310(0x63D890).
//   TOL_APP_PUMP_FRAME=1    Queue the app loop entry 0x00259780 every 4th VBlank.
//
// Experimental movie-stage knobs kept for reproducing earlier measurements
// ------------------------------------------------------------------------
//   TOL_HOLD_ACTIVE=1       Force the busy word 0x003BB2C0 to 1 in moviePumpBootstrap.
//   TOL_SLOT_COPY=1         Load the 0x1E0-byte reference slot block (TOL_SLOT_FILE, default
//                           logs/ref_slots/movie_slots.bin) into movie state+0x160 when picCount==0.
//   TOL_IPU_HOST_STREAM=1   Feed the guest IPU directly from a host file (TOL_IPU_HOST_FILE,
//                           TOL_IPU_HOST_OFFSET, TOL_IPU_HOST_LENGTH) instead of the guest CRI reader.

class PS2Runtime;

namespace tol::features::introMovie
{
    // Installs the per-VBlank movie pump and, on the SDL-GPU build, starts the host FFmpeg decode
    // worker (TOL_HOST_MOVIE, on by default). Call from tol::installOverrides().
    void install(PS2Runtime &runtime);

    // True when the host-side decoding path is enabled (TOL_HOST_MOVIE unset or truthy).
    // Exposed for callers that want to report the active movie mode.
    bool hostPlaybackEnabled();
} // namespace tol::features::introMovie
