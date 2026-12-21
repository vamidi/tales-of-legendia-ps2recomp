// Opening movie feature: host-side FFmpeg decode/present of MOVIE.AFS plus the guest movie pump.
// See intro_movie.h for the game stage, timeline and every environment switch.

#include "intro_movie.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2_ipu.h"
#include "runtime/ee_scheduler.h"
#include "runtime/features/common/feature_state.h"
#include "runtime/tol_env.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

// The host movie player loads FFmpeg entry points dynamically (see AvDyn), so the headers are only
// needed when the SDL-GPU backend (which owns the presentation surface) is compiled in.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#ifdef TOL_HAS_SDLGPU
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#endif

// Runtime presentation hooks (defined in ps2_runtime.cpp). While a host movie is playing the runtime
// asks these whether to present at host rate and calls the host presenter instead of the guest GS
// image.
#ifdef TOL_HAS_SDLGPU
namespace tol_host_movie
{
    // Implemented in src/gfx/backends/sdlgpu/sdlgpu_backend.cpp: copy RGBA pixels into the backend's
    // movie surface, hide/clear it, and present the newest frame on the current thread without
    // reading any guest GS state.
    void publish(const std::uint8_t *rgba, std::uint32_t width, std::uint32_t height);
    void clear();
    bool present();
} // namespace tol_host_movie
#endif

extern bool (*g_tolHostMovieActiveFn)();
extern bool (*g_tolHostMoviePresentFn)();
// Defined in ps2_runtime.cpp: exposes "the host film has ended" to runtime diagnostics.
extern bool (*g_tolFilmEndedFn)();

namespace tol::features::introMovie
{
    using namespace tol::state;

    bool hostPlaybackEnabled()
    {
        // True when the host-side decoding path is enabled. TOL_HOST_MOVIE is on by default; any
        // value starting with 0/n/N/f/F turns it off (the guest CRI/VDEC path then has to do the
        // work).
        const std::string value = tol::env::str("TOL_HOST_MOVIE");
        if (value.empty())
            return true;
        return !(value[0] == '0' || value[0] == 'n' || value[0] == 'N' || value[0] == 'f' || value[0] == 'F');
    }

    namespace
    {
#ifdef TOL_HAS_SDLGPU
        // ---------------------------------------------------------------------------------------------
        // Host-side decoder: FFmpeg DLL shim, AFS member AVIO source and wall-clock decode worker.
        // ---------------------------------------------------------------------------------------------
        // Dynamic FFmpeg. The prebuilt import libs do not resolve under lld-link in this target, so
        // the player resolves the handful of av* entry points from the staged DLLs at runtime. The
        // headers only provide types and constants; no FFmpeg symbol is referenced from this TU.
        struct AvDyn
        {
            HMODULE avutil = nullptr;
            HMODULE avcodec = nullptr;
            HMODULE avformat = nullptr;
            HMODULE swscale = nullptr;
            decltype(&av_malloc) p_av_malloc = nullptr;
            decltype(&av_frame_alloc) p_av_frame_alloc = nullptr;
            decltype(&av_packet_alloc) p_av_packet_alloc = nullptr;
            decltype(&av_packet_unref) p_av_packet_unref = nullptr;
            decltype(&avformat_alloc_context) p_avformat_alloc_context = nullptr;
            decltype(&avio_alloc_context) p_avio_alloc_context = nullptr;
            decltype(&avformat_open_input) p_avformat_open_input = nullptr;
            decltype(&avformat_find_stream_info) p_avformat_find_stream_info = nullptr;
            decltype(&av_read_frame) p_av_read_frame = nullptr;
            decltype(&avcodec_find_decoder) p_avcodec_find_decoder = nullptr;
            decltype(&avcodec_alloc_context3) p_avcodec_alloc_context3 = nullptr;
            decltype(&avcodec_parameters_to_context) p_avcodec_parameters_to_context = nullptr;
            decltype(&avcodec_open2) p_avcodec_open2 = nullptr;
            decltype(&avcodec_send_packet) p_avcodec_send_packet = nullptr;
            decltype(&avcodec_receive_frame) p_avcodec_receive_frame = nullptr;
            decltype(&sws_getContext) p_sws_getContext = nullptr;
            decltype(&sws_scale) p_sws_scale = nullptr;
            decltype(&sws_freeContext) p_sws_freeContext = nullptr;
            bool ready = false;

            // Loads the four FFmpeg DLLs (avutil, avcodec, avformat, swscale) from the directory of
            // tol.exe and resolves the entry points used by the decoded-frame pipeline.
            bool load()
            {
                if (ready)
                    return true;
                // Load from the executable's own directory explicitly: tol is launched with a
                // different working directory and the default search does not always include the app
                // dir here.
                char exePath[MAX_PATH] = {};
                GetModuleFileNameA(nullptr, exePath, MAX_PATH);
                std::string exeDir(exePath);
                const std::size_t slash = exeDir.find_last_of("\\/");
                if (slash != std::string::npos)
                    exeDir.resize(slash);
                auto open = [&exeDir](const char *a, const char *b) -> HMODULE {
                    const std::string pa = exeDir.empty() ? std::string(a) : exeDir + "\\" + a;
                    HMODULE h = LoadLibraryA(pa.c_str());
                    if (h == nullptr && b != nullptr)
                    {
                        const std::string pb = exeDir.empty() ? std::string(b) : exeDir + "\\" + b;
                        h = LoadLibraryA(pb.c_str());
                    }
                    if (h == nullptr)
                        std::fprintf(stderr, "[hostmovie] LoadLibrary %s failed err=%lu (exeDir '%s')\n", a,
                                     static_cast<unsigned long>(GetLastError()), exeDir.c_str());
                    return h;
                };
                avutil = open("avutil-59.dll", "avutil.dll");
                avcodec = open("avcodec-61.dll", "avcodec.dll");
                avformat = open("avformat-61.dll", "avformat.dll");
                swscale = open("swscale-8.dll", "swscale.dll");
                if (avutil == nullptr || avcodec == nullptr || avformat == nullptr || swscale == nullptr)
                    return false;
                auto get = [](HMODULE m, const char *n) -> void * {
                    return m != nullptr ? reinterpret_cast<void *>(GetProcAddress(m, n)) : nullptr;
                };
                p_av_malloc = reinterpret_cast<decltype(p_av_malloc)>(get(avutil, "av_malloc"));
                p_av_frame_alloc = reinterpret_cast<decltype(p_av_frame_alloc)>(get(avutil, "av_frame_alloc"));
                p_av_packet_alloc = reinterpret_cast<decltype(p_av_packet_alloc)>(get(avcodec, "av_packet_alloc"));
                p_av_packet_unref = reinterpret_cast<decltype(p_av_packet_unref)>(get(avcodec, "av_packet_unref"));
                p_avformat_alloc_context = reinterpret_cast<decltype(p_avformat_alloc_context)>(
                    get(avformat, "avformat_alloc_context"));
                p_avio_alloc_context =
                    reinterpret_cast<decltype(p_avio_alloc_context)>(get(avformat, "avio_alloc_context"));
                p_avformat_open_input =
                    reinterpret_cast<decltype(p_avformat_open_input)>(get(avformat, "avformat_open_input"));
                p_avformat_find_stream_info = reinterpret_cast<decltype(p_avformat_find_stream_info)>(
                    get(avformat, "avformat_find_stream_info"));
                p_av_read_frame = reinterpret_cast<decltype(p_av_read_frame)>(get(avformat, "av_read_frame"));
                p_avcodec_find_decoder =
                    reinterpret_cast<decltype(p_avcodec_find_decoder)>(get(avcodec, "avcodec_find_decoder"));
                p_avcodec_alloc_context3 = reinterpret_cast<decltype(p_avcodec_alloc_context3)>(
                    get(avcodec, "avcodec_alloc_context3"));
                p_avcodec_parameters_to_context = reinterpret_cast<decltype(p_avcodec_parameters_to_context)>(
                    get(avcodec, "avcodec_parameters_to_context"));
                p_avcodec_open2 = reinterpret_cast<decltype(p_avcodec_open2)>(get(avcodec, "avcodec_open2"));
                p_avcodec_send_packet =
                    reinterpret_cast<decltype(p_avcodec_send_packet)>(get(avcodec, "avcodec_send_packet"));
                p_avcodec_receive_frame =
                    reinterpret_cast<decltype(p_avcodec_receive_frame)>(get(avcodec, "avcodec_receive_frame"));
                p_sws_getContext = reinterpret_cast<decltype(p_sws_getContext)>(get(swscale, "sws_getContext"));
                p_sws_scale = reinterpret_cast<decltype(p_sws_scale)>(get(swscale, "sws_scale"));
                p_sws_freeContext = reinterpret_cast<decltype(p_sws_freeContext)>(get(swscale, "sws_freeContext"));
                ready = p_av_malloc && p_av_frame_alloc && p_av_packet_alloc && p_av_packet_unref &&
                        p_avformat_alloc_context && p_avio_alloc_context && p_avformat_open_input &&
                        p_avformat_find_stream_info && p_av_read_frame && p_avcodec_find_decoder &&
                        p_avcodec_alloc_context3 && p_avcodec_parameters_to_context && p_avcodec_open2 &&
                        p_avcodec_send_packet && p_avcodec_receive_frame && p_sws_getContext && p_sws_scale &&
                        p_sws_freeContext;
                if (!ready)
                    std::fprintf(stderr,
                                 "[hostmovie] proc load av_malloc=%d frame_alloc=%d open_input=%d "
                                 "find_decoder=%d open2=%d sws_get=%d\n",
                                 p_av_malloc != nullptr, p_av_frame_alloc != nullptr,
                                 p_avformat_open_input != nullptr, p_avcodec_find_decoder != nullptr,
                                 p_avcodec_open2 != nullptr, p_sws_getContext != nullptr);
                return ready;
            }
        };

        // Everything the decode worker and the custom AVIO reader need for one playback.
        struct HostMovieState
        {
            AVFormatContext *fmt = nullptr; // demuxer over the AFS member (custom AVIO)
            AVCodecContext *dec = nullptr;  // video decoder
            SwsContext *sws = nullptr;      // converter from decoder pixel format to RGBA
            AVFrame *frame = nullptr;       // decoded picture
            AVPacket *packet = nullptr;     // compressed packet
            std::uint8_t *rgba = nullptr;   // RGBA staging buffer passed to tol_host_movie::publish
            std::FILE *file = nullptr;      // MOVIE.AFS
            std::uint64_t base = 0u;        // member-0 data offset inside the AFS container
            std::uint64_t size = 0u;        // member-0 byte length
            std::uint64_t pos = 0u;         // current read cursor inside the member
            int videoIndex = -1;            // stream index of the video track
            int rgbaW = 0;                  // current RGBA staging width
            int rgbaH = 0;                  // current RGBA staging height
            double fps = 30.0;              // stream frame rate (wall-clock pacing)
            double durationSec = 0.0;       // content duration (last-2-seconds early release)
            std::uint64_t framesDecoded = 0u;
            std::uint64_t published = 0u;
            bool open = false;
            bool eof = false;
            bool started = false;
            bool cleared = false; // tol_host_movie::clear() has been called at EOF
        };

        class HostMovieDecoder
        {
        public:
            static HostMovieDecoder &instance()
            {
                static HostMovieDecoder decoder;
                return decoder;
            }

            // Starts the wall-clock decode worker once. Called from install and from the per-VBlank
            // hook.
            void tick()
            {
                if (started_ || !hostPlaybackEnabled())
                    return;
                started_ = true;
                // Let the runtime present at host rate while the film is on screen.
                g_tolHostMovieActiveFn = &HostMovieDecoder::activeThunk;
                g_tolHostMoviePresentFn = &HostMovieDecoder::presentThunk;
                std::thread([this] { worker(); }).detach();
            }

        private:
            AvDyn av_;
            HostMovieState state_;
            bool started_ = false;

            static std::uint32_t le32(const std::uint8_t *p)
            {
                return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
                       (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
            }

            // FFmpeg custom AVIO read callback over the AFS member [base, base+size) inside MOVIE.AFS.
            static int readCallback(void *opaque, std::uint8_t *buf, int bufSize)
            {
                auto *s = static_cast<HostMovieState *>(opaque);
                if (s->pos >= s->size)
                    return AVERROR_EOF;
                const int n = static_cast<int>(
                    std::min<std::uint64_t>(static_cast<std::uint64_t>(bufSize), s->size - s->pos));
                if (std::fseek(s->file, static_cast<long>(s->base + s->pos), SEEK_SET) != 0)
                    return AVERROR_EOF;
                const std::size_t r = std::fread(buf, 1, static_cast<std::size_t>(n), s->file);
                s->pos += r;
                return static_cast<int>(r);
            }

            // FFmpeg custom AVIO seek callback over the same member.
            static std::int64_t seekCallback(void *opaque, std::int64_t offset, int whence)
            {
                auto *s = static_cast<HostMovieState *>(opaque);
                if (whence == AVSEEK_SIZE)
                    return static_cast<std::int64_t>(s->size);
                std::int64_t np = 0;
                if (whence == SEEK_SET)
                    np = offset;
                else if (whence == SEEK_CUR)
                    np = static_cast<std::int64_t>(s->pos) + offset;
                else if (whence == SEEK_END)
                    np = static_cast<std::int64_t>(s->size) + offset;
                else
                    return -1;
                if (np < 0)
                    np = 0;
                if (static_cast<std::uint64_t>(np) > s->size)
                    np = static_cast<std::int64_t>(s->size);
                s->pos = static_cast<std::uint64_t>(np);
                return np;
            }

            // Opens MOVIE.AFS (or TOL_HOST_MOVIE_FILE), reads member 0 (the opening film) through the
            // custom AVIO callbacks and sets up the FFmpeg decoder + RGBA conversion context.
            bool open()
            {
                HostMovieState &s = state_;
                const std::string path = tol::env::str("TOL_HOST_MOVIE_FILE", "data/CD/AFS/MOVIE.AFS");
                s.file = std::fopen(path.c_str(), "rb");
                if (s.file == nullptr)
                {
                    std::fprintf(stderr, "[hostmovie] cannot open %s\n", path.c_str());
                    return false;
                }
                // AFS header: "AFS\0" magic, version, then the member-1 offset/size pair. The first
                // member (index 0, the opening film) has its offset at hdr+8 and its size at hdr+12.
                std::uint8_t hdr[16] = {};
                if (std::fread(hdr, 1, 16, s.file) != 16 || std::memcmp(hdr, "AFS\0", 4) != 0)
                {
                    std::fprintf(stderr, "[hostmovie] %s is not an AFS archive\n", path.c_str());
                    return false;
                }
                s.base = le32(hdr + 8);  // member 0 offset
                s.size = le32(hdr + 12); // member 0 size
                s.pos = 0;
                std::fseek(s.file, 0, SEEK_SET);

                if (!av_.load())
                {
                    std::fprintf(stderr, "[hostmovie] FFmpeg DLLs not found\n");
                    return false;
                }
                auto *iobuf = static_cast<unsigned char *>(av_.p_av_malloc(1u << 15));
                AVIOContext *avio = av_.p_avio_alloc_context(iobuf, 1 << 15, 0, &s, readCallback, nullptr,
                                                             seekCallback);
                if (avio == nullptr)
                    return false;
                s.fmt = av_.p_avformat_alloc_context();
                if (s.fmt == nullptr)
                    return false;
                s.fmt->pb = avio;
                s.fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
                if (av_.p_avformat_open_input(&s.fmt, nullptr, nullptr, nullptr) < 0)
                {
                    std::fprintf(stderr, "[hostmovie] avformat_open_input failed\n");
                    return false;
                }
                if (av_.p_avformat_find_stream_info(s.fmt, nullptr) < 0)
                    return false;
                for (unsigned i = 0; i < s.fmt->nb_streams; ++i)
                {
                    if (s.fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
                    {
                        s.videoIndex = static_cast<int>(i);
                        break;
                    }
                }
                if (s.videoIndex < 0)
                    return false;
                AVStream *videoStream = s.fmt->streams[s.videoIndex];
                {
                    const AVRational fr =
                        videoStream->avg_frame_rate.num ? videoStream->avg_frame_rate : videoStream->r_frame_rate;
                    const double f = av_q2d(fr);
                    if (f > 1.0 && f < 240.0)
                        s.fps = f;
                }
                // Content duration, used to release the guest boot loop a couple of seconds before
                // the film ends (the guest's own decoder reaches EOF slightly ahead of the
                // wall-clock paced host decoder).
                if (s.fmt->duration != AV_NOPTS_VALUE && s.fmt->duration > 0)
                    s.durationSec =
                        static_cast<double>(s.fmt->duration) / static_cast<double>(AV_TIME_BASE);
                else if (videoStream->duration != AV_NOPTS_VALUE && videoStream->duration > 0)
                    s.durationSec = static_cast<double>(videoStream->duration) * av_q2d(videoStream->time_base);
                std::fprintf(stderr, "[hostmovie] duration=%.2fs fps=%.2f\n", s.durationSec, s.fps);
                AVCodecParameters *par = videoStream->codecpar;
                const AVCodec *codec = av_.p_avcodec_find_decoder(par->codec_id);
                if (codec == nullptr)
                    return false;
                s.dec = av_.p_avcodec_alloc_context3(codec);
                if (s.dec == nullptr || av_.p_avcodec_parameters_to_context(s.dec, par) < 0 ||
                    av_.p_avcodec_open2(s.dec, codec, nullptr) < 0)
                    return false;
                s.packet = av_.p_av_packet_alloc();
                s.frame = av_.p_av_frame_alloc();
                s.open = s.packet != nullptr && s.frame != nullptr;
                std::fprintf(stderr, "[hostmovie] %s member0 off=0x%llX size=%llu codec=%s %dx%d\n", path.c_str(),
                             static_cast<unsigned long long>(s.base),
                             static_cast<unsigned long long>(s.size),
                             codec->name != nullptr ? codec->name : "?", par->width, par->height);
                return s.open;
            }

            // Converts the decoded frame to RGBA (creating/resizing the SwsContext when the dimensions
            // change) and hands it to the SDL-GPU backend's movie surface.
            void publishRgba()
            {
                HostMovieState &s = state_;
                const int w = s.frame->width;
                const int h = s.frame->height;
                if (w <= 0 || h <= 0)
                    return;
                if (s.sws == nullptr || s.rgbaW != w || s.rgbaH != h)
                {
                    if (s.sws != nullptr)
                        av_.p_sws_freeContext(s.sws);
                    s.sws = av_.p_sws_getContext(w, h, static_cast<AVPixelFormat>(s.frame->format), w, h,
                                                 AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
                    s.rgbaW = w;
                    s.rgbaH = h;
                    if (s.rgba == nullptr)
                        s.rgba = static_cast<std::uint8_t *>(
                            av_.p_av_malloc(static_cast<std::size_t>(w) * h * 4u + 64u));
                }
                if (s.sws == nullptr || s.rgba == nullptr)
                    return;
                std::uint8_t *dst[4] = {s.rgba, nullptr, nullptr, nullptr};
                int dstStride[4] = {w * 4, 0, 0, 0};
                av_.p_sws_scale(s.sws, s.frame->data, s.frame->linesize, 0, h, dst, dstStride);
                tol_host_movie::publish(s.rgba, static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
                ++s.published;
                hostMovieActive.store(true, std::memory_order_relaxed);
            }

            // Pulls one decoded video frame from FFmpeg (feeding packets on EAGAIN). Returns false at
            // EOF/error and sets s.eof so the worker stops.
            bool decodeOne()
            {
                HostMovieState &s = state_;
                for (;;)
                {
                    const int ret = av_.p_avcodec_receive_frame(s.dec, s.frame);
                    if (ret == 0)
                    {
                        publishRgba();
                        return true;
                    }
                    if (ret == AVERROR(EAGAIN))
                    {
                        if (av_.p_av_read_frame(s.fmt, s.packet) < 0)
                        {
                            s.eof = true;
                            return false;
                        }
                        if (s.packet->stream_index == s.videoIndex)
                            av_.p_avcodec_send_packet(s.dec, s.packet);
                        av_.p_av_packet_unref(s.packet);
                        continue;
                    }
                    s.eof = true;
                    return false;
                }
            }

            // Wall-clock decode worker: advances the film to the frame that should be on screen now,
            // independent of the guest VBlank rate (which runs at the emulation speed). Publishes into
            // the backend's buffer; the runtime present hook then shows it every loop iteration.
            void worker()
            {
                HostMovieState &s = state_;
                std::chrono::steady_clock::time_point start{};
                for (;;)
                {
                    if (!s.started)
                    {
                        if (!waitUntilReady() || !open())
                        {
                            std::this_thread::sleep_for(std::chrono::milliseconds(16));
                            continue;
                        }
                        s.started = true;
                        start = std::chrono::steady_clock::now();
                        std::fprintf(stderr, "[hostmovie] decode worker started (fps=%.2f)\n", s.fps);
                    }
                    const double rawElapsed =
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                    const double elapsed = rawElapsed * playbackSpeed();
                    const std::uint64_t target = static_cast<std::uint64_t>(elapsed * s.fps);
                    // Release the guest boot loop before the film's last moment: the guest's own CRI
                    // decoder reaches EOF a fraction of a second ahead of the wall-clock paced host
                    // decoder, and that is exactly when it re-enters the unit-1 node (measured:
                    // [cardinit] mode=1 at t=106.46s, host EOF right after).
                    if (s.durationSec > 1.0 && elapsed >= s.durationSec - 2.0)
                        hostMovieEnded.store(true, std::memory_order_relaxed);
                    logClock(rawElapsed, elapsed, target);
                    if (decodeBudget(target))
                        return;
                    std::this_thread::sleep_for(std::chrono::milliseconds(8));
                }
            }

            // Waits for the movie loader node (or TOL_HOST_MOVIE_NOW / EARLY trigger) and the optional
            // post-logo hold so the guest can draw its own "NOW LOADING" screen first.
            bool waitUntilReady()
            {
                // Start where the game's own opening movie starts: right after the three logo cards,
                // when the movie-phase loader node is built. MOVIE.MBS is opened much earlier (during
                // boot), so using it would cover the cards.
                static const bool sNow = tol::env::present("TOL_HOST_MOVIE_NOW");
                static const bool sEarly = tol::env::present("TOL_HOST_MOVIE_EARLY");
                const bool ready = sNow || (sEarly ? hostMovieRequested.load(std::memory_order_relaxed)
                                                   : movieLoaderBuilt.load(std::memory_order_relaxed));
                if (!ready)
                    return false;
                if (sNow)
                    return true;
                static const auto sLoadHold = std::chrono::milliseconds([] {
                    const char *value = tol::env::cstr("TOL_BOOT_LOADING_MS");
                    const int parsed = value != nullptr ? std::atoi(value) : -1;
                    return parsed >= 0 ? parsed : 6000;
                }());
                static std::chrono::steady_clock::time_point sHoldUntil{};
                const auto now = std::chrono::steady_clock::now();
                if (sHoldUntil.time_since_epoch().count() == 0)
                    sHoldUntil = now + sLoadHold;
                return now >= sHoldUntil;
            }

            static double playbackSpeed()
            {
                static const double sSpeed = [] {
                    const char *value = tol::env::cstr("TOL_HOST_MOVIE_SPEED");
                    const double parsed = value != nullptr ? std::atof(value) : 1.0;
                    return parsed > 0.0 ? parsed : 1.0;
                }();
                return sSpeed;
            }

            // Once a second: content time vs wall clock, and how many frames were published.
            void logClock(double rawElapsed, double elapsed, std::uint64_t target)
            {
                static auto sLastLog = std::chrono::steady_clock::now();
                const auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration<double>(now - sLastLog).count() < 1.0)
                    return;
                sLastLog = now;
                HostMovieState &s = state_;
                std::fprintf(stderr, "[hostmovie] t=%.2fs target=%llu decoded=%llu published=%llu active=%d\n",
                             elapsed, static_cast<unsigned long long>(target),
                             static_cast<unsigned long long>(s.framesDecoded),
                             static_cast<unsigned long long>(s.published),
                             hostMovieActive.load(std::memory_order_relaxed) ? 1 : 0);
                if (!tol::env::present("TOL_TRACE_MOVIE_CLOCK"))
                    return;
                uint64_t guestVblank = 0u;
                if (runtimeInstance != nullptr)
                    guestVblank = runtimeInstance->memory().gs().vsyncTick.load(std::memory_order_relaxed);
                std::fprintf(stderr,
                             "[movieclock] wall=%.2f content=%.2f guestVblank=%llu ipuCmds=%llu framesDecoded=%llu "
                             "active=%d\n",
                             rawElapsed, elapsed, static_cast<unsigned long long>(guestVblank),
                             static_cast<unsigned long long>(ps2x::ipu::command_count()),
                             static_cast<unsigned long long>(s.framesDecoded),
                             hostMovieActive.load(std::memory_order_relaxed) ? 1 : 0);
            }

            // Decodes up to 240 frames to reach the target. Returns true when the film reached EOF
            // and the worker should exit.
            bool decodeBudget(std::uint64_t target)
            {
                HostMovieState &s = state_;
                int budget = 240;
                while (!s.eof && s.framesDecoded < target && budget-- > 0)
                {
                    if (!decodeOne())
                        break;
                    ++s.framesDecoded;
                }
                if (!s.eof)
                    return false;
                if (s.cleared)
                    return true;
                s.cleared = true;
                tol_host_movie::clear();
                hostMovieActive.store(false, std::memory_order_relaxed);
                hostMovieEnded.store(true, std::memory_order_relaxed);
                hostMovieCleared.store(true, std::memory_order_relaxed);
                std::fprintf(stderr, "[hostmovie] end of movie; returning to the guest renderer\n");
                return true;
            }

            // Predicate the runtime's present loop calls while TOL_HOST_MOVIE is playing.
            bool isActive() const { return hostMovieActive.load(std::memory_order_relaxed); }

            // Runtime presenter hook: draw the newest host frame through the backend's movie path (no
            // guest GS state), so guest VU1/GS work cannot stall playback. Returns false when no
            // frame is buffered yet.
            bool present()
            {
                if (!hostMovieActive.load(std::memory_order_relaxed))
                    return false;
                try
                {
                    return tol_host_movie::present();
                }
                catch (...)
                {
                    return false;
                }
            }

            static bool activeThunk() { return instance().isActive(); }
            static bool presentThunk() { return instance().present(); }
        };
#else
        // Without the SDL-GPU backend there is no host presentation surface; the per-VBlank hook only
        // drives the guest movie pump.
        struct HostMovieDecoder
        {
            static HostMovieDecoder &instance()
            {
                static HostMovieDecoder decoder;
                return decoder;
            }
            void tick() {}
        };
#endif // TOL_HAS_SDLGPU

        // ---------------------------------------------------------------------------------------------
        // Guest movie pump: optional movie-stage state seeding / host IPU stream + per-frame scheduler.
        // ---------------------------------------------------------------------------------------------
        class MoviePumpFeature
        {
        public:
            static MoviePumpFeature &instance()
            {
                static MoviePumpFeature pump;
                return pump;
            }

            void install(PS2Runtime &runtime)
            {
                // TOL_MOVIE_PUMP_FRAME: drive the movie update 0x264AE8 from the scheduler's per-VBlank
                // hook instead of the 0x204ED0 wait node (which only runs once). TOL_MOVIE_NODE_FRAME
                // additionally dispatches the reference movie-phase node itself
                // (0x206310(a0=0x63D890), vtable 0x3D47D0 slot +0xC) every frame, which is what the
                // reference scene loop does.
                const bool moviePump = tol::env::present("TOL_MOVIE_PUMP_FRAME");
                const bool appPump = tol::env::present("TOL_APP_PUMP_FRAME");
                const bool hostMovie = hostPlaybackEnabled();
                if (!moviePump && !appPump && !hostMovie)
                    return;
                const bool nodeEveryFrame = tol::env::present("TOL_MOVIE_NODE_FRAME");
                runtime.eeScheduler().setHostFrameCallback(
                    [this, &runtime, nodeEveryFrame, moviePump, appPump]() {
                        onFrame(runtime, nodeEveryFrame, moviePump, appPump);
                    });
#ifdef TOL_HAS_SDLGPU
                // TOL_HOST_MOVIE: start the wall-clock decode worker right away, so playback is not
                // gated on the guest VBlank rate (which is ~1/s during boot).
                if (hostMovie)
                    HostMovieDecoder::instance().tick();
#endif
                std::fprintf(stderr, "[movie] per-frame pump installed (node=%d)\n", nodeEveryFrame ? 1 : 0);
            }

        private:
            uint32_t nodeFrame_ = 0u;
            uint32_t nodeCalls_ = 0u;
            uint32_t appFrames_ = 0u;
            uint32_t appCalls_ = 0u;
            uint32_t movieFrame_ = 0u;
            uint64_t lastIpuCommands_ = 0u;
            uint32_t idleFrames_ = 0u;
            bool slotLoaded_ = false;
            bool slotHasData_ = false;
            std::array<uint8_t, 0x1E0> slotBlock_ = {};
            bool hostStreamStarted_ = false;

            // Resolves the movie object the first time. The reference path 0x265688/0x267580 is
            // reached without going through 0x268570, so movieObj may still be 0: the movie object is
            // the one whose +0x1C70 holds a valid player state.
            //
            // Guest movie object layout used here:
            //   0x00B64A40  movie object (reference)
            //   +0x1C70     player state pointer (must be in RDRAM)
            //   state+0x160 4-slot ring header copied by TOL_SLOT_COPY
            //   state+0x168 picture count
            //   state+0x16C.. slot data
            void bootstrap(PS2Runtime &runtime, uint8_t *rdram, R5900Context *ctx)
            {
                if (movieObj < 0x00100000u || movieObj + 0x1C74u >= PS2_RAM_SIZE)
                {
                    constexpr uint32_t kKnownMovieObject = 0x00B64A40u;
                    const uint32_t st = runtime.Load32(rdram, ctx, kKnownMovieObject + 0x1C70u);
                    if (st >= 0x00100000u && st + 0x200u < PS2_RAM_SIZE)
                    {
                        movieObj = kKnownMovieObject;
                        std::fprintf(stderr, "[pump-frame] resolved movie object 0x%08X state=0x%08X\n",
                                     movieObj, st);
                    }
                }
                if (movieObj < 0x00100000u || movieObj + 0x1C74u >= PS2_RAM_SIZE)
                    return;
                const uint32_t state = runtime.Load32(rdram, ctx, movieObj + 0x1C70u);
                if (state < 0x00100000u || state + 0x200u >= PS2_RAM_SIZE)
                    return;
                if (tol::env::present("TOL_HOLD_ACTIVE"))
                    runtime.Store32(rdram, ctx, 0x003BB2C0u, 1u);
                uint32_t picCount = runtime.Load32(rdram, ctx, state + 0x168u);
                if (tol::env::present("TOL_SLOT_COPY") && picCount == 0u)
                    copyReferenceSlots(runtime, rdram, ctx, state);
                if (tol::env::present("TOL_IPU_HOST_STREAM"))
                    feedHostStream(runtime, rdram, ctx);
            }

            void copyReferenceSlots(PS2Runtime &runtime, uint8_t *rdram, R5900Context *ctx, uint32_t state)
            {
                if (!slotLoaded_)
                {
                    slotLoaded_ = true;
                    const std::string path = tol::env::str("TOL_SLOT_FILE", "logs/ref_slots/movie_slots.bin");
                    std::ifstream f(path, std::ios::binary);
                    if (f)
                    {
                        f.read(reinterpret_cast<char *>(slotBlock_.data()),
                               static_cast<std::streamsize>(slotBlock_.size()));
                        slotHasData_ = static_cast<size_t>(f.gcount()) == slotBlock_.size();
                    }
                }
                if (!slotHasData_)
                    return;
                for (size_t i = 0u; i < slotBlock_.size(); ++i)
                    runtime.Store8(rdram, ctx, state + 0x160u + static_cast<uint32_t>(i), slotBlock_[i]);
                runtime.Store32(rdram, ctx, state + 0x16Cu + 0xDCu, 0u);
                runtime.Store32(rdram, ctx, state + 0x16Cu + 0xDCu + 4u, 0u);
                std::fprintf(stderr, "[pump-frame] copied slots count=%u mode160=%u\n",
                             runtime.Load32(rdram, ctx, state + 0x168u),
                             runtime.Load32(rdram, ctx, state + 0x160u));
            }

            void feedHostStream(PS2Runtime &runtime, uint8_t *rdram, R5900Context *ctx)
            {
                if (!hostStreamStarted_)
                {
                    hostStreamStarted_ = true;
                    const std::string path = tol::env::str("TOL_IPU_HOST_FILE", "data/CD/AFS/MOVIE.AFS");
                    const unsigned long long off = tol::env::unsignedInteger("TOL_IPU_HOST_OFFSET", 0x800ull);
                    const unsigned long long len = tol::env::unsignedInteger("TOL_IPU_HOST_LENGTH", 0ull);
                    ps2x::ipu::host_stream_open(path.c_str(), off, len);
                    // Kick the guest's IPU channel registers (DMA start + command) so the guest's VDEC
                    // path starts consuming the host stream.
                    runtime.Store32(rdram, ctx, 0x1000B410u, 0x00926100u);
                    runtime.Store32(rdram, ctx, 0x1000B420u, 0x00004000u);
                    runtime.Store32(rdram, ctx, 0x1000B400u, 0x00000100u);
                    std::fprintf(stderr, "[pump-frame] host stream %s off=0x%llx\n", path.c_str(), off);
                }
                // Keep feeding: when the previous chunk completed, start the next one. The host
                // cursor continues, so the decoder sees one continuous bitstream in ring-sized pieces.
                if (ps2x::ipu::host_stream_active() &&
                    (runtime.Load32(rdram, ctx, 0x1000B400u) & 0x00000100u) == 0u)
                {
                    runtime.Store32(rdram, ctx, 0x1000B410u, 0x00926100u);
                    runtime.Store32(rdram, ctx, 0x1000B420u, 0x00004000u);
                    runtime.Store32(rdram, ctx, 0x1000B400u, 0x00000100u);
                }
            }

            void onFrame(PS2Runtime &runtime, bool nodeEveryFrame, bool moviePump, bool appPump)
            {
                uint8_t *rdram = runtime.memory().getRDRAM();
                R5900Context *ctx = &runtime.cpu();
#ifdef TOL_HAS_SDLGPU
                // TOL_HOST_MOVIE: decode/present the opening movie every VBlank, even while the guest
                // is busy.
                HostMovieDecoder::instance().tick();
#endif
                if (moviePump)
                    bootstrap(runtime, rdram, ctx);
                const uint32_t pc = ctx->pc;
                const bool guestBusy = (pc >= 0x0012A000u && pc < 0x00134000u) ||
                                       (pc >= 0x001B0000u && pc < 0x001C0000u) ||
                                       (pc >= 0x0024C000u && pc < 0x00280000u) ||
                                       (pc >= 0x00300000u && pc < 0x00310000u);
                if (guestBusy)
                    return;
                if (appPump && queueAppPump(runtime, *ctx, pc))
                    return;
                if (!moviePump)
                    return;
                if (ipuBusy())
                    return;
                if (queueNodePump(runtime, *ctx, nodeEveryFrame, pc))
                    return;
                if (movieObj < 0x00100000u || movieObj + 0x1C74u >= PS2_RAM_SIZE)
                    return;
                if (((++movieFrame_) & 1u) != 0u)
                    return;
                GuestInvocation mv{};
                mv.kind = GuestInvocationKind::Interrupt;
                mv.context = *ctx;
                mv.context.pc = 0x00264AE8u;
                SET_GPR_U32(&mv.context, 4, movieObj);
                SET_GPR_U32(&mv.context, 29, 0u);
                SET_GPR_U32(&mv.context, 31, 0u);
                runtime.eeScheduler().queueInvocation(std::move(mv));
            }

            bool queueAppPump(PS2Runtime &runtime, R5900Context &ctx, uint32_t pc)
            {
                // TOL_APP_PUMP_FRAME: the guest's vblank event stubs (types 5/6 -> 0x1B7870/0x1B7888 ->
                // FUN_00259780) only fire twice in the port, so the app task loop (and with it the
                // movie subsystem update) stops. Queue the same entry the event would call, every 4th
                // VBlank, and never while the app code itself is on the PC.
                const bool inApp = (pc >= 0x00259000u && pc < 0x0025A000u) ||
                                   (pc >= 0x00268000u && pc < 0x00269000u);
                if (inApp || (++appFrames_ % 4u) != 0u)
                    return false;
                GuestInvocation app{};
                app.kind = GuestInvocationKind::Interrupt;
                app.context = ctx;
                app.context.pc = 0x00259780u;
                SET_GPR_U32(&app.context, 4, 0x00B64A40u);
                SET_GPR_U32(&app.context, 29, 0u);
                SET_GPR_U32(&app.context, 31, 0u);
                runtime.eeScheduler().queueInvocation(std::move(app));
                if ((++appCalls_ % 50u) == 0u)
                    std::fprintf(stderr, "[appstate] app-loop pump #%u (pc=0x%08X)\n", appCalls_, pc);
                return true;
            }

            // Do not stack another update while the decoder is making progress: 0x12C2D8 runs a deep
            // call and each queued invocation adds a frame to the EE invocation stack. Only refill
            // after the IPU command counter has been still for a few frames (chunk finished).
            bool ipuBusy()
            {
                const uint64_t commands = ps2x::ipu::command_count();
                if (commands != lastIpuCommands_)
                {
                    lastIpuCommands_ = commands;
                    idleFrames_ = 0u;
                    return true;
                }
                if (++idleFrames_ < 20u)
                    return true;
                idleFrames_ = 0u;
                return false;
            }

            bool queueNodePump(PS2Runtime &runtime, R5900Context &ctx, bool nodeEveryFrame, uint32_t pc)
            {
                if (!nodeEveryFrame || !movieLoaderBuilt)
                    return false;
                // Alternate: reference movie node on even slots, movie update 0x264AE8 on odd ones.
                if ((++nodeFrame_ & 1u) == 0u)
                    return false;
                GuestInvocation node{};
                node.kind = GuestInvocationKind::Interrupt;
                node.context = ctx;
                node.context.pc = 0x00206310u;
                SET_GPR_U32(&node.context, 4, 0x0063D890u);
                SET_GPR_U32(&node.context, 29, 0u);
                SET_GPR_U32(&node.context, 31, 0u);
                runtime.eeScheduler().queueInvocation(std::move(node));
                if ((++nodeCalls_ % 50u) == 0u)
                    std::fprintf(stderr, "[movie] node-frame dispatch #%u (pc=0x%08X)\n", nodeCalls_, pc);
                return true;
            }
        };
    } // namespace

    void install(PS2Runtime &runtime)
    {
        // Expose the host film's end state to the scheduler/runtime diagnostics.
        g_tolFilmEndedFn = []() { return tol::state::hostMovieEnded.load(std::memory_order_relaxed); };
        MoviePumpFeature::instance().install(runtime);
    }
} // namespace tol::features::introMovie
