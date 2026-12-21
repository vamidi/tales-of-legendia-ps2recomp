#pragma once

// =====================================================================================================
// FEATURE: App state gates (app unlock / per-frame state / init success)
// =====================================================================================================
//
// Game stage
// ----------
// After the startup cards the boot loader creates the app object and runs its per-frame state
// machine. Four guest functions form the gating chain observed in the port:
//
//   0x00259AD8  FUN_00259AD8  returns the global app transition state at 0x003B9A24. FUN_00259A98
//                             mirrors a task field into it around a transition; in the port it is
//                             still 1 after the cards, so FUN_00259848 skips every app step and
//                             FUN_00268570 is never entered.
//   0x00268570  FUN_00268570  dispatches the per-frame subsystems (FUN_00268688 -> FUN_002686B0 ->
//                             FUN_0026DD48(app, 2), the movie update) only for app state 2..4
//                             (`*(app+0x48)`). The port sits in state 1. The live app pointer is
//                             registered at 0x003BB28C; FUN_00268458 stops the registered vblank app
//                             loop (0x00259480) after two passes while 0x003BB28C is 0.
//   0x00269958  FUN_00269958  is the app create's method-3 init dispatch. FUN_00269578 registers the
//                             app only when this returns 0; one subsystem init returns nonzero in the
//                             port, so 0x003BB28C stays 0.
//
// Environment switches (diagnostics, all default off; they wrap the real functions)
// ----------------------------------------------------------------------------------
//   TOL_APP_UNLOCK=1       Wrap 0x00259AD8 and force its return value to 0 so the per-frame app
//                          loop proceeds.
//   TOL_APP_FORCE_STATE=1  Wrap 0x00268570, register the live app at 0x003BB28C if empty, and
//                          promote app state `*(app+0x48)` from 1 to 2 so the movie subsystem is
//                          stepped. Needs TOL_APP_UNLOCK.
//   TOL_APP_SET_READY=1    With TOL_APP_FORCE_STATE: set `*(app+0x9B4)` from 0 to 1 (the reference's
//                          stream setup leaves it 1; the port's skipped init leaves it 0).
//   TOL_APP_INIT_OK=1      Wrap 0x00269958 and force its return value to 0 so the app create
//                          registers the app; subsystems that did run keep their effects (including
//                          the CRI stream open).

class PS2Runtime;

namespace tol::features::appStateGates
{
    // Installs the opt-in app-state gate wrappers enabled by TOL_APP_UNLOCK / TOL_APP_FORCE_STATE /
    // TOL_APP_SET_READY / TOL_APP_INIT_OK. Call from tol::installOverrides() after loadELF() has
    // populated the function table.
    void install(PS2Runtime &runtime);
} // namespace tol::features::appStateGates
