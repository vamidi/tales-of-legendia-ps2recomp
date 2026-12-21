#pragma once

// =====================================================================================================
// FEATURE: Movie-stage completion gate (FUN_00206210)
// =====================================================================================================
//
// Game stage
// ----------
// After the three startup logo cards the boot loader builds the movie-phase node (0x0063D890,
// vtable 0x003D47D0, update 0x00206310). The node loops until its completion test FUN_00206210
// returns nonzero; the loader then advances to the title screen.
//
// Why this module exists
// ----------------------
// The guest's IPU/CRI decoder never completes a picture in this port (see features/movie/intro_movie.h),
// so the real done test stays 0 forever and the 0x206310 stage would loop forever. The film the player
// actually sees is the host decode, so this gate makes the stage live exactly as long as that host film:
//   * stage done = 0 while the host film is active
//   * stage done = 1 at the real host EOF so the loader advances to the title
//
// Environment switches
// --------------------
//   TOL_NO_MOVIE_SYNC_HOST=1  Opt out of the host-film gate (default is on with host playback).
//   TOL_MOVIE_SYNC_HOST=1     Force the gate on even if host playback is off.
//   TOL_MOVIE_STAGE_KEEP=1    Diagnostic: never report the stage done (keeps the stage alive).
//   TOL_TRACE_MOVIE_DONE=1    Log stage/other calls, the scene manager fields and the final sync transition.

class PS2Runtime;

namespace tol::features::movieStageGate
{
    // Wraps FUN_00206210 (0x00206210) with the host-film gate. Call from tol::installOverrides()
    // after loadELF() has populated the function table.
    void install(PS2Runtime &runtime);
} // namespace tol::features::movieStageGate
