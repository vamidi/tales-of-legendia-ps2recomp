#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "runtime/tol_env.h"
#include <tlhelp32.h>
#include <dbghelp.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>

#include "host_profiler.h"

// winmm: raise the system timer resolution, or Sleep(1) returns every ~15.6 ms and the sampler runs at 60 Hz.
extern "C" __declspec(dllimport) unsigned int __stdcall timeBeginPeriod(unsigned int period);
extern "C" __declspec(dllimport) unsigned int __stdcall timeEndPeriod(unsigned int period);

namespace tol
{
    namespace
    {
        // Open-addressed, power-of-two, fixed size: the sampler must not allocate while a thread is suspended.
        // A full table simply stops recording (counted), so a pathological RIP spread cannot corrupt anything.
        constexpr size_t kSlots = 1u << 15;
        struct Slot
        {
            DWORD tid = 0;      // sampled thread; system DLLs live at 0x7FF..., too wide to pack with the RIP
            uintptr_t addr = 0;
            uint32_t count = 0;
        };
        Slot g_slots[kSlots];
        std::atomic<uint32_t> g_paused{0}; // >0 while a thread is suspended: no printing/allocating
        std::atomic<bool> g_running{false};
        std::atomic<uint64_t> g_samples{0};
        std::atomic<uint64_t> g_dropped{0};
        std::thread g_thread;
        int g_intervalMs = 2;
        int g_reportSeconds = 10;

        std::string threadDescription(HANDLE handle)
        {
            if (handle == nullptr)
                return {};
            using GetThreadDescriptionFn = HRESULT(WINAPI *)(HANDLE, PWSTR *);
            static GetThreadDescriptionFn fn = [] {
                HMODULE kernel32 = GetModuleHandleW(L"Kernel32.dll");
                return kernel32 ? reinterpret_cast<GetThreadDescriptionFn>(
                                      GetProcAddress(kernel32, "GetThreadDescription"))
                                : nullptr;
            }();
            if (fn == nullptr)
                return {};
            PWSTR wide = nullptr;
            const HRESULT hr = fn(handle, &wide);
            std::string out;
            if (SUCCEEDED(hr) && wide != nullptr)
            {
                const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
                if (needed > 1)
                {
                    out.resize(static_cast<size_t>(needed - 1));
                    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), needed, nullptr, nullptr);
                }
                LocalFree(wide);
            }
            return out;
        }

        inline size_t hashAddr(uintptr_t addr)
        {
            uint64_t x = static_cast<uint64_t>(addr);
            x ^= x >> 33;
            x *= 0xff51afd7ed558ccdull;
            x ^= x >> 33;
            return static_cast<size_t>(x) & (kSlots - 1u);
        }

        void record(DWORD tid, uintptr_t addr)
        {
            // Tag every sample with the thread it came from: two threads of this process are near-equally
            // busy during the boot, so an untagged histogram is a 50/50 blend that names neither ones cost.
            size_t i = hashAddr(addr ^ (static_cast<uintptr_t>(tid) * 0x9E3779B97F4A7C15ull));
            for (size_t probe = 0; probe < 64u; ++probe)
            {
                Slot &slot = g_slots[(i + probe) & (kSlots - 1u)];
                if (slot.addr == addr && slot.tid == tid)
                {
                    ++slot.count;
                    return;
                }
                if (slot.addr == 0u)
                {
                    slot.tid = tid;
                    slot.addr = addr;
                    slot.count = 1;
                    return;
                }
            }
            g_dropped.fetch_add(1u, std::memory_order_relaxed);
        }

        // ---- symbolisation (only ever called with nothing suspended) -------------------------------

        struct Symbolizer
        {
            bool ready = false;
            HANDLE process = nullptr;

            Symbolizer()
            {
                process = GetCurrentProcess();
                SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_NO_PROMPTS);
                ready = SymInitialize(process, nullptr, TRUE) != FALSE;
            }

            // Returns "module!Symbol+0xNN (file:line)" or "" when nothing resolves.
            bool resolve(uintptr_t addr, char *out, size_t outSize)
            {
                if (!ready)
                {
                    std::snprintf(out, outSize, "0x%p", reinterpret_cast<void *>(addr));
                    return false;
                }
                IMAGEHLP_MODULE64 module{};
                module.SizeOfStruct = sizeof(module);
                const char *moduleName = "?";
                if (SymGetModuleInfo64(process, static_cast<DWORD64>(addr), &module))
                {
                    moduleName = module.LoadedImageName[0] ? module.LoadedImageName : module.ModuleName;
                    const char *slash = std::strrchr(moduleName, '\\');
                    if (slash)
                    {
                        moduleName = slash + 1;
                    }
                }

                alignas(SYMBOL_INFO) char symbolStorage[sizeof(SYMBOL_INFO) + 512] = {};
                SYMBOL_INFO *symbol = reinterpret_cast<SYMBOL_INFO *>(symbolStorage);
                symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
                symbol->MaxNameLen = 511;
                DWORD64 displacement = 0;
                const char *name = nullptr;
                if (SymFromAddr(process, static_cast<DWORD64>(addr), &displacement, symbol))
                {
                    name = symbol->Name;
                }

                IMAGEHLP_LINE64 line{};
                line.SizeOfStruct = sizeof(line);
                DWORD lineDisplacement = 0;
                char lineText[160] = "";
                if (SymGetLineFromAddr64(process, static_cast<DWORD64>(addr), &lineDisplacement, &line))
                {
                    const char *file = std::strrchr(line.FileName, '\\');
                    file = file ? file + 1 : line.FileName;
                    std::snprintf(lineText, sizeof(lineText), " (%s:%lu)", file,
                                  static_cast<unsigned long>(line.LineNumber));
                }

                if (name)
                {
                    std::snprintf(out, outSize, "%s!%s+0x%llX%s", moduleName, name,
                                  static_cast<unsigned long long>(displacement), lineText);
                }
                else
                {
                    std::snprintf(out, outSize, "%s+0x%llX%s", moduleName,
                                  static_cast<unsigned long long>(addr), lineText);
                }
                return name != nullptr;
            }
        };

        struct Entry
        {
            DWORD tid;
            uintptr_t addr;
            uint32_t count;
        };

        // One symboliser for the whole run: SymInitialize enumerates the module and the first SymFromAddr
        // lazily loads tol.pdb, which for a 13.5k-function image is seconds and hundreds of MB. Doing that per
        // report would perturb the measurement it is taking.
        Symbolizer &symbolizer()
        {
            static Symbolizer instance;
            return instance;
        }

        void report(const char *label, const std::vector<Entry> &entries, uint64_t total, size_t top)
        {
            Symbolizer &symbols = symbolizer();
            std::fprintf(stderr, "[hostprof] %s samples=%llu dropped=%llu\n", label,
                         static_cast<unsigned long long>(total),
                         static_cast<unsigned long long>(g_dropped.load(std::memory_order_relaxed)));
            // Per-thread sections: the process has two near-equally busy threads during the boot (the EE
            // executor and the GS/presenter side), and an aggregate top-N is dominated by whichever won the
            // last sampling window, which names neither one. `top` is applied per thread here.
            DWORD lastTid = 0xFFFFFFFFu;
            size_t printedForTid = 0u;
            for (size_t i = 0; i < entries.size(); ++i)
            {
                if (entries[i].tid != lastTid)
                {
                    lastTid = entries[i].tid;
                    printedForTid = 0u;
                    std::fprintf(stderr, "[hostprof] -- tid=%lu --\n", static_cast<unsigned long>(lastTid));
                }
                if (++printedForTid > top)
                {
                    continue;
                }
                char text[768];
                symbols.resolve(entries[i].addr, text, sizeof(text));
                const double share = total ? 100.0 * entries[i].count / static_cast<double>(total) : 0.0;
                // The raw address is always printed so the sample can also be resolved offline through
                // build/tol2/src/runtime/tol.map when the PDB lookup fails or is too slow.
                std::fprintf(stderr, "[hostprof]   %5.1f%%  %7u  tid=%-6lu 0x%llX  %s\n", share, entries[i].count,
                             static_cast<unsigned long>(entries[i].tid),
                             static_cast<unsigned long long>(entries[i].addr), text);
            }
            std::fflush(stderr);
        }

        // Copies the table, keeping only entries created since `previous` (for the per-window report).
        std::vector<Entry> snapshotTable()
        {
            std::vector<Entry> out;
            out.reserve(1024);
            for (size_t i = 0; i < kSlots; ++i)
            {
                if (g_slots[i].addr != 0u)
                {
                    out.push_back(Entry{g_slots[i].tid, g_slots[i].addr, g_slots[i].count});
                }
            }
            std::sort(out.begin(), out.end(), [](const Entry &l, const Entry &r) { return l.count > r.count; });
            return out;
        }

        struct ThreadPick
        {
            DWORD tid = 0;
            HANDLE handle = nullptr;
            uint64_t cpu100ns = 0;
        };

        // Busiest thread over the last refresh window, excluding this one.
        std::vector<ThreadPick> refreshThreads()
        {
            std::vector<ThreadPick> threads;
            HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snapshot == INVALID_HANDLE_VALUE)
            {
                return threads;
            }
            const DWORD self = GetCurrentThreadId();
            THREADENTRY32 entry{};
            entry.dwSize = sizeof(entry);
            if (Thread32First(snapshot, &entry))
            {
                do
                {
                    if (entry.th32OwnerProcessID != GetCurrentProcessId() || entry.th32ThreadID == self)
                    {
                        continue;
                    }
                    HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                                   THREAD_QUERY_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION,
                                               FALSE, entry.th32ThreadID);
                    if (handle == nullptr)
                    {
                        continue;
                    }
                    FILETIME created{}, exited{}, kernel{}, user{};
                    if (!GetThreadTimes(handle, &created, &exited, &kernel, &user))
                    {
                        CloseHandle(handle);
                        continue;
                    }
                    const uint64_t cpu = (static_cast<uint64_t>(kernel.dwHighDateTime) << 32 | kernel.dwLowDateTime) +
                                         (static_cast<uint64_t>(user.dwHighDateTime) << 32 | user.dwLowDateTime);
                    threads.push_back(ThreadPick{entry.th32ThreadID, handle, cpu});
                } while (Thread32Next(snapshot, &entry));
            }
            CloseHandle(snapshot);
            return threads;
        }

        void samplerLoop(int intervalMs, int reportSeconds, uint64_t targetTid, std::string targetName)
        {
            timeBeginPeriod(1);
            std::vector<ThreadPick> threads;
            uint64_t lastReportMs = GetTickCount64();
            uint64_t lastRefreshMs = 0;
            HANDLE watched = nullptr;
            DWORD watchedTid = 0;

            // A forced thread (TOL_SAMPLE_HOST_TID) removes all guessing: the picker can only choose by CPU
            // time, and a thread that blocks a lot can still win a window if the rest are idle.
            if (targetTid != 0u)
            {
                watched = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
                                     FALSE, static_cast<DWORD>(targetTid));
                watchedTid = watched ? static_cast<DWORD>(targetTid) : 0u;
                std::fprintf(stderr, "[hostprof] pinned to tid=%lu (%s)\n", static_cast<unsigned long>(watchedTid),
                             watched ? "ok" : "OpenThread failed");
            }

            while (g_running.load(std::memory_order_relaxed))
            {
                const uint64_t now = GetTickCount64();

                // Re-pick every 2 s unless the user pinned a thread. The original condition also tested
                // `watchedTid == 0u`, which pinned the very first pick forever: the sampler profiled whatever
                // happened to be busiest in the first two seconds of the boot and ignored every later phase.
                if (targetTid == 0u && (watched == nullptr || now - lastRefreshMs >= 2000u))
                {
                    std::vector<ThreadPick> fresh = refreshThreads();
                    HANDLE best = nullptr;
                    DWORD bestTid = 0;
                    uint64_t bestDelta = 0;
                    DWORD secondTid = 0;
                    uint64_t secondDelta = 0;
                    for (ThreadPick &candidate : fresh)
                    {
                        if (!targetName.empty())
                        {
                            const std::string description = threadDescription(candidate.handle);
                            if (description.find(targetName) == std::string::npos)
                            {
                                CloseHandle(candidate.handle);
                                candidate.handle = nullptr;
                                continue;
                            }
                        }
                        uint64_t previous = 0;
                        for (const ThreadPick &old : threads)
                        {
                            if (old.tid == candidate.tid)
                            {
                                previous = old.cpu100ns;
                                break;
                            }
                        }
                        const uint64_t delta = candidate.cpu100ns > previous ? candidate.cpu100ns - previous : 0;
                        if (delta >= bestDelta)
                        {
                            secondDelta = bestDelta;
                            secondTid = bestTid;
                            bestDelta = delta;
                            best = candidate.handle;
                            bestTid = candidate.tid;
                        }
                        else if (delta >= secondDelta)
                        {
                            secondDelta = delta;
                            secondTid = candidate.tid;
                        }
                    }
                    for (ThreadPick &old : threads)
                    {
                        if (old.handle != best)
                        {
                            CloseHandle(old.handle);
                        }
                    }
                    threads = std::move(fresh);
                    watched = best;
                    if (bestTid != watchedTid)
                    {
                        const std::string bestName = threadDescription(best);
                        std::fprintf(stderr,
                                     "[hostprof] pick tid=%lu name=%s cpu=+%llums  runner-up tid=%lu cpu=+%llums (%zu "
                                     "threads)\n",
                                     static_cast<unsigned long>(bestTid), bestName.empty() ? "?" : bestName.c_str(),
                                     static_cast<unsigned long long>(bestDelta / 10000ull),
                                     static_cast<unsigned long>(secondTid),
                                     static_cast<unsigned long long>(secondDelta / 10000ull), threads.size());
                        watchedTid = bestTid;
                    }
                    lastRefreshMs = now;
                }

                if (watched != nullptr)
                {
                    if (SuspendThread(watched) != static_cast<DWORD>(-1))
                    {
                        CONTEXT context{};
                        context.ContextFlags = CONTEXT_CONTROL;
                        if (GetThreadContext(watched, &context))
                        {
                            record(watchedTid, static_cast<uintptr_t>(context.Rip));
                            g_samples.fetch_add(1u, std::memory_order_relaxed);
                        }
                        ResumeThread(watched);
                    }
                }

                if (reportSeconds > 0 && now - lastReportMs >= static_cast<uint64_t>(reportSeconds) * 1000u)
                {
                    lastReportMs = now;
                    static const bool windowed = std::getenv("TOL_SAMPLE_HOST_WINDOW") != nullptr;
                    static const int topN = [] {
                        const char *value = std::getenv("TOL_SAMPLE_HOST_TOP");
                        const int parsed = value != nullptr ? std::atoi(value) : 0;
                        return parsed > 0 ? parsed : 45;
                    }();
                    const std::vector<Entry> table = snapshotTable();
                    report(windowed ? "window" : "cumulative", table, g_samples.load(std::memory_order_relaxed),
                           static_cast<size_t>(topN));
                    if (windowed)
                    {
                        for (size_t i = 0u; i < kSlots; ++i)
                        {
                            g_slots[i].tid = 0;
                            g_slots[i].addr = 0;
                            g_slots[i].count = 0;
                        }
                        g_samples.store(0u, std::memory_order_relaxed);
                    }
                }

                Sleep(static_cast<DWORD>(intervalMs < 1 ? 1 : intervalMs));
            }

            for (ThreadPick &item : threads)
            {
                CloseHandle(item.handle);
            }
            if (watched != nullptr)
            {
                CloseHandle(watched);
            }
            timeEndPeriod(1);
        }
    } // namespace

    bool startHostProfiler()
    {
        const char *spec = tol::env::cstr("TOL_SAMPLE_HOST");
        if (spec == nullptr)
        {
            return false;
        }
        const long parsed = std::atol(spec);
        g_intervalMs = parsed > 0 ? static_cast<int>(parsed) : 2;
        if (const char *rep = tol::env::cstr("TOL_SAMPLE_HOST_REPORT"))
        {
            const long seconds = std::atol(rep);
            g_reportSeconds = seconds > 0 ? static_cast<int>(seconds) : 10;
        }
        g_running.store(true, std::memory_order_relaxed);
        uint64_t forcedTid = 0u;
        if (const char *forced = tol::env::cstr("TOL_SAMPLE_HOST_TID"))
        {
            forcedTid = static_cast<uint64_t>(std::strtoul(forced, nullptr, 10));
        }
        std::string forcedName;
        if (const char *forced = tol::env::cstr("TOL_SAMPLE_HOST_THREAD"))
        {
            forcedName = forced;
        }
        g_thread = std::thread(samplerLoop, g_intervalMs, g_reportSeconds, forcedTid, forcedName);
        std::fprintf(stderr, "[hostprof] sampling every %d ms, reporting every %d s\n", g_intervalMs,
                     g_reportSeconds);
        return true;
    }

    void stopHostProfiler()
    {
        if (!g_running.exchange(false, std::memory_order_relaxed))
        {
            return;
        }
        if (g_thread.joinable())
        {
            g_thread.join();
        }
        const std::vector<Entry> table = snapshotTable();
        report("final", table, g_samples.load(std::memory_order_relaxed), 40);
    }
} // namespace tol
