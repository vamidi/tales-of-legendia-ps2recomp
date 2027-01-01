#pragma once
// Native CRI audio for Tales of Legendia, adapted from Tales of the Abyss's src/cri_audio (finding 013).
// TOL_CRI_AUDIO selects the path:
//   native (the default) PS2RNA's ExecServer, GetNumData, GetNumRoom and SetTransSw are replaced: ADXT's
//                        ring PCM goes to host FIFOs and is mixed with CRI_ADX_Driver's arithmetic
//                        (cri_mixer.h) into the port's 48 kHz stereo output.
//   cri / 0 / off        CRI's own path (the emulated PS2RNA / IxAudio modules, unchanged)
// TOL_CRI_AUDIO_DUMP=<file.wav> keeps the pure CRI mix.
class PS2Runtime;

namespace tol::cri_audio
{
    // Reads TOL_CRI_AUDIO and installs the overrides and the host output hook; call after loadELF().
    void install(PS2Runtime &runtime);
}
