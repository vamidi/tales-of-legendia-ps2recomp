// TOL_WATCH_PAGE=<page[,page...]>: name every writer of a watched 8 KiB GS
// local-memory page, in order.
//
// Page numbers are the GS's own 8 KiB units, i.e. a texture at TBP0 14976 lives
// in page 468 and a framebuffer at FBP 224 in page 224. Every write path that
// can land in local memory reports here with its identity - transfer upload,
// guest CPU write, local-to-local copy, target resolve - so "who overwrote this
// page after the upload" is answered by the log order.
//
// Uploads happen every frame and would drown the rest, so they are counted and
// only printed with TOL_WATCH_UPLOADS=1. The frame boundary prints one line with
// the counts per writer, which is the compact timeline:
//
//   [watch] === frame 91: upload=66 resolve=0 cpuwrite=0 localcopy=0 ===
//
// The probe is inert unless TOL_WATCH_PAGE is set; both page set and options
// are parsed once.
#pragma once

#include "runtime/tol_env.h"

#include "gfx/gs/gs_vram.h"

#include <bitset>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace tol::gfx::watch {

enum Writer { kUpload = 0, kResolve, kCpuWrite, kLocalCopy, kLocalToLocal, kWriterCount };

inline const char *writerName(int w) {
    switch (w) {
    case kUpload: return "upload";
    case kResolve: return "resolve";
    case kCpuWrite: return "cpuwrite";
    case kLocalCopy: return "localcopy";
    case kLocalToLocal: return "tolocal";
    default: return "?";
    }
}

inline int writerOf(const char *name) {
    for (int i = 0; i < kWriterCount; ++i)
        if (std::strcmp(name, writerName(i)) == 0)
            return i;
    return kWriterCount;
}

inline const std::bitset<kGsPageCount> &pages() {
    static const std::bitset<kGsPageCount> set = [] {
        std::bitset<kGsPageCount> out;
        const char *spec = tol::env::cstr("TOL_WATCH_PAGE");
        if (spec == nullptr)
            return out;
        const char *cursor = spec;
        while (*cursor != '\0') {
            char *end = nullptr;
            const unsigned long value = std::strtoul(cursor, &end, 0);
            if (end == cursor)
                break;
            if (value < kGsPageCount)
                out.set(static_cast<size_t>(value));
            cursor = (*end == ',') ? end + 1 : end;
        }
        return out;
    }();
    return set;
}

inline bool active() {
    return pages().any();
}

inline bool uploadsShown() {
    static const bool shown = tol::env::present("TOL_WATCH_UPLOADS");
    return shown;
}

inline bool hits(const GsPageSet &touched) {
    return (touched & pages()).any();
}

// Per-frame counters, printed and cleared at the frame boundary.
struct Counters {
    uint32_t byWriter[kWriterCount] = {};
    uint32_t total = 0u;
    uint32_t peakPages = 0u;
};

inline Counters &counters() {
    static Counters c;
    return c;
}

inline uint32_t &writeCount() {
    static uint32_t count = 0u;
    return count;
}

// Presented-frame counter, incremented by the backend on every present whether
// or not anything is watched. Probes stamp their lines with it, because one
// frame of this game is worth thousands of draws and wall seconds drift by 3x
// between runs - only the frame number orders an upload against a draw.
inline uint32_t &frameNumber() {
    static uint32_t frame = 0u;
    return frame;
}

// `detail` is a caller-formatted one-liner; `suspicious` marks writes that
// destroy data (a resolve over a page a transfer just wrote).
inline void report(const char *writer, const GsPageSet &touched, bool suspicious,
                   const char *detail) {
    if (!hits(touched))
        return;
    const int w = writerOf(writer);
    Counters &c = counters();
    if (w < kWriterCount)
        ++c.byWriter[w];
    const uint32_t pagesHit = static_cast<uint32_t>((touched & pages()).count());
    if (pagesHit > c.peakPages)
        c.peakPages = pagesHit;
    ++c.total;
    ++writeCount();
    static uint32_t sLines = 0u;
    if (sLines >= 2000u)
        return;
    if (w == kUpload && !uploadsShown())
        return;
    static const uint32_t sFromFrame = [] {
        const char *v = tol::env::cstr("TOL_WATCH_FROM_FRAME");
        return v != nullptr ? static_cast<uint32_t>(std::strtoul(v, nullptr, 0)) : 0u;
    }();
    if (frameNumber() < sFromFrame)
        return;
    ++sLines;
    std::fprintf(stderr, "[watch] #%u %-10s pages=%u%s %s\n", sLines, writer, pagesHit,
                 suspicious ? " !!" : "", detail);
}

// Frame boundary: one line when a watched page was written since the previous
// one, with the per-writer counts, then the counters restart.
inline void frameBoundary(uint32_t frame) {
    if (!active())
        return;
    Counters &c = counters();
    if (c.total == 0u)
        return;
    std::fprintf(stderr, "[watch] === frame %u: ", frame);
    for (int i = 0; i < kWriterCount; ++i)
        std::fprintf(stderr, "%s=%u%s", writerName(i), c.byWriter[i],
                     i + 1 < kWriterCount ? " " : "");
    std::fprintf(stderr, " peakPages=%u ===\n", c.peakPages);
    c = Counters{};
}

} // namespace tol::gfx::watch
