// Standalone check for the movie audio decoder: decodes MOVIE.AFS member 0 and prints its rate/length, then
// checks the first output second is non-silent. Run from the repo root:
//   clang-cl /nologo /std:c++20 /EHsc /O2 /I src\cri_audio ^
//       /Fe:movie_audio_selftest.exe src\cri_audio\movie_audio_selftest.cpp src\cri_audio\movie_audio.cpp
#include "movie_audio.h"

#include <cstdio>
#include <vector>

using namespace tol::cri_audio;

namespace
{
    bool g_active = true;
    bool activeQuery() { return g_active; }
}

int main()
{
    MovieAudio audio;
    audio.setActiveQuery(&activeQuery);
    if (!audio.load("data/CD/AFS/MOVIE.AFS"))
    {
        std::fprintf(stderr, "movie_audio_selftest: load failed\n");
        return 1;
    }
    std::printf("movie_audio_selftest: %u Hz, %zu frames, %zu non-zero\n", audio.rate(),
                audio.frameCount(), audio.nonZeroFrames());
    std::vector<int16_t> out(48000u * 2u, 0);
    audio.pull(out.data(), 48000u);
    size_t nonZero = 0;
    int peak = 0;
    for (const int16_t sample : out)
    {
        if (sample != 0)
            ++nonZero;
        const int magnitude = sample < 0 ? -sample : sample;
        if (magnitude > peak)
            peak = magnitude;
    }
    std::printf("movie_audio_selftest: first second non-zero samples=%zu peak=%d\n", nonZero, peak);
    if (nonZero <= 1000u || peak <= 100)
    {
        std::fprintf(stderr, "movie_audio_selftest: FAIL (silent or too quiet)\n");
        return 2;
    }
    std::printf("movie_audio_selftest: PASS\n");
    return 0;
}
