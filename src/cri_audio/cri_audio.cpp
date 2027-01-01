// TOL_CRI_AUDIO (cri_audio.h). PS2RNA Ver 1.26's four data/transport entries are where the PCM path is cut:
//   ExecServer 0x001b43e0, GetNumData 0x001b41c0, GetNumRoom 0x001b4158, SetTransSw 0x001b3f30.
#include "cri_audio.h"
#include "cri_engine.h"
#include "movie_audio.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/features/common/feature_state.h"
#include "runtime/tol_env.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

// ps2_native_iop.cpp owns the raylib audio stream that plays the emulated IOP's SPU2 output. The CRI mix is
// added into the same stream (no new device, same resampling and volume/pause controls).
extern "C" void ps2_native_iop_set_host_mix(void (*mix)(int16_t *frames, unsigned int count));

namespace tol::cri_audio
{
    namespace
    {
        constexpr uint32_t kExecServer = 0x001b43e0u;
        constexpr uint32_t kGetNumData = 0x001b41c0u;
        constexpr uint32_t kGetNumRoom = 0x001b4158u;
        constexpr uint32_t kSetTransSw = 0x001b3f30u;

        uint32_t regU32(const R5900Context *ctx, int reg) { return getRegU32(ctx, reg); }

        bool g_criEnabled = false;
        bool g_movieEnabled = false;

        bool envEnabled(const char *name)
        {
            const char *value = std::getenv(name);
            if (value == nullptr || *value == '\0')
                return false;
            return std::string(value) != "0" && std::string(value) != "off" && std::string(value) != "false" &&
                   std::string(value) != "cri";
        }

        void returnU32(R5900Context *ctx, uint32_t value)
        {
            setReturnU32(ctx, value);
            ctx->pc = getRegU32(ctx, 31);
        }

        // Runs on the raylib audio thread with the SPU2's stereo frames already in <frames>. Adds the pure CRI
        // mix (saturated) so both sound sources share one stream and its volume/pause control.
        void hostMix(int16_t *frames, unsigned int count)
        {
            if (frames == nullptr || count == 0u)
                return;
            thread_local std::vector<int16_t> mix;
            mix.resize(static_cast<size_t>(count) * 2u);
            if (g_criEnabled)
                engine().pullMix(mix.data(), count);
            else
                std::fill(mix.begin(), mix.end(), int16_t{0});
            if (g_movieEnabled)
                movieAudio().pull(mix.data(), count);
            for (size_t i = 0; i < mix.size(); ++i)
            {
                const int32_t sum = static_cast<int32_t>(frames[i]) + static_cast<int32_t>(mix[i]);
                frames[i] = static_cast<int16_t>(std::clamp(sum, -32768, 32767));
            }
        }

        bool hostMovieActiveQuery() { return tol::state::hostMovieActive.load(std::memory_order_relaxed); }

        void startMovieAudio()
        {
            MovieAudio &movie = movieAudio();
            movie.setActiveQuery(&hostMovieActiveQuery);
            double speed = 1.0;
            if (const char *value = tol::env::cstr("TOL_HOST_MOVIE_SPEED"); value && *value)
            {
                const double parsed = std::atof(value);
                if (parsed > 0.0)
                    speed = parsed;
            }
            movie.setSpeed(speed);
            const std::string path = tol::env::str("TOL_HOST_MOVIE_FILE", "data/CD/AFS/MOVIE.AFS");
            std::thread([path] { movieAudio().load(path.c_str()); }).detach();
        }

        void nativeExecServer(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            (void)runtime;
            engine().setGuestMemory(rdram);
            engine().execServer();
            returnU32(ctx, 0u);
        }

        void nativeGetNumData(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            (void)rdram;
            (void)runtime;
            returnU32(ctx, engine().getNumData(regU32(ctx, 4)));
        }

        void nativeGetNumRoom(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            (void)rdram;
            (void)runtime;
            returnU32(ctx, engine().getNumRoom(regU32(ctx, 4)));
        }

        void nativeSetTransSw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            (void)rdram;
            (void)runtime;
            engine().setTransSw(regU32(ctx, 4), regU32(ctx, 5));
            returnU32(ctx, 0u);
        }
    }

    void install(PS2Runtime &runtime)
    {
        g_criEnabled = envEnabled("TOL_CRI_AUDIO");
        g_movieEnabled = envEnabled("TOL_MOVIE_AUDIO");

        if (!g_criEnabled && !g_movieEnabled)
        {
            // Opt-in only: the default build leaves PS2RNA, IxAudio/KORG and the audio device untouched so
            // rendering work is not affected by the native audio paths. Set TOL_CRI_AUDIO=native and/or
            // TOL_MOVIE_AUDIO=1 to enable them.
            ps2_native_iop_set_host_mix(nullptr);
            return;
        }

        if (g_movieEnabled)
        {
            // Movie audio is independent of CRI's mode: decode the opening film's ADX stream on a worker
            // thread and add it to the same host output stream while the host movie is on screen.
            startMovieAudio();
        }
        ps2_native_iop_set_host_mix(&hostMix);
        if (!g_criEnabled)
        {
            return;
        }

        struct Override
        {
            uint32_t address;
            PS2Runtime::RecompiledFunction function;
            const char *name;
        };
        const Override overrides[] = {
            {kExecServer, &nativeExecServer, "PS2RNA_ExecServer"},
            {kGetNumData, &nativeGetNumData, "PS2RNA_GetNumData"},
            {kGetNumRoom, &nativeGetNumRoom, "PS2RNA_GetNumRoom"},
            {kSetTransSw, &nativeSetTransSw, "PS2RNA_SetTransSw"},
        };
        for (const Override &entry : overrides)
        {
            if (runtime.lookupFunction(entry.address) == nullptr)
            {
                std::fprintf(stderr, "[cri-audio] no recompiled function at 0x%08X (%s): CRI's own path\n",
                             entry.address, entry.name);
                return;
            }
        }
        for (const Override &entry : overrides)
            runtime.replaceFunction(entry.address, entry.function);

        const std::string resample = tol::env::str("TOL_CRI_RESAMPLE", "sinc");
        const bool useSinc = resample != "off" && resample != "linear" && resample != "0";
        if (resample != "sinc" && resample != "off" && resample != "linear" && resample != "0")
            std::fprintf(stderr, "[cri-audio] unknown TOL_CRI_RESAMPLE=%s: sinc used\n", resample.c_str());
        engine().setResample(useSinc);

        if (const char *dump = tol::env::cstr("TOL_CRI_AUDIO_DUMP"); dump && *dump)
            engine().openDump(dump);
        std::fprintf(stderr,
                     "[cri-audio] native: CRI's music and voices mixed on the host (PS2RNA 1.26, "
                     "ExecServer 0x001b43e0, resample %s)\n",
                     useSinc ? "sinc" : "driver");
    }
}
