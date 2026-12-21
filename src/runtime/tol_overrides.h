#pragma once

class PS2Runtime;

namespace tol
{
    // Installs native overrides for guest system code that has no host counterpart - the IOP/SIF services the
    // game drives directly instead of through the HLE stubs.
    //
    // The per-game-stage features live under runtime/features/ (boot_logos, intro_movie, title_screen)
    // and are installed from installOverrides(); shared state is in features/common/feature_state.h.
    //
    // Call after loadELF(): the function table must be populated before replaceFunction() can find a slot, and
    // loadELF() also rewrites the IO paths that later overrides may need.
    void installOverrides(PS2Runtime &runtime);
}
