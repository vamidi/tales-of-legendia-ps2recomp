// Host instruction-pointer profiler for the EE thread.
//
// Why this exists: the boot-speed work localised the slowdown to "4 us of host time per guest safe point,
// of which the runtime hook is 1.25 %". That leaves the recompiled guest code, but a *guest-PC* profile cannot
// say which emitted construct costs the time - the generated code stores ctx->pc before every instruction, so
// the guest pc is almost always the instruction the guest is on, whatever the host is busy with. This samples
// the host RIP instead, which is the only thing that can separate "the emitted per-instruction ctx->pc store"
// from "the C++ call the emitter made" from "the runtime function behind it".
//
// Design notes:
//   * It must never deadlock the target. While a thread is suspended the sampler allocates nothing, takes no
//     lock and calls no CRT function: it hashes the RIP into a preallocated open-addressed table and resumes.
//     Printing and symbolisation happen only when nothing is suspended.
//   * It does not need to be told which thread to watch. Every couple of seconds it takes a thread snapshot and
//     picks the one that burned the most CPU since the last refresh - that is the EE thread during the boot,
//     and it stays correct if the busy thread later changes.
//   * Symbols come from the PDB next to the executable (DbgHelp, local only, no symbol server).
//
// Usage:
//   TOL_SAMPLE_HOST=1        sample every 2 ms, report every 10 s  (cumulative + window top 20)
//   TOL_SAMPLE_HOST=<ms>     sampling interval
//   TOL_SAMPLE_HOST_REPORT=<s>   report interval (default 10)

#ifndef TOL_RUNTIME_HOST_PROFILER_H
#define TOL_RUNTIME_HOST_PROFILER_H

namespace tol
{
    // Starts the sampler when TOL_SAMPLE_HOST is set; returns false (and does nothing) otherwise.
    bool startHostProfiler();

    // Stops the sampler and prints a final cumulative report. Safe to call when not started.
    void stopHostProfiler();
}

#endif // TOL_RUNTIME_HOST_PROFILER_H
