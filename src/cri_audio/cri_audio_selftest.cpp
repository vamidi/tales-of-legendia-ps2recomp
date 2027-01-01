// Standalone self-test for the native CRI audio engine (no game runtime, no emulator needed).
// Build (from the repo root, with MSVC's clang-cl environment):
//   clang-cl /nologo /std:c++20 /EHsc /O2 /Fe:cri_audio_selftest.exe ^
//       src/cri_audio/cri_audio_selftest.cpp src/cri_audio/cri_engine.cpp src/cri_audio/cri_mixer.cpp
#include "cri_engine.h"
#include "adx_hd_upsampler.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace tol;

namespace
{
    constexpr uint32_t kSj = 0x00100100u;
    constexpr uint32_t kSjVtable = 0x00100200u;
    constexpr uint32_t kSjBuffer = 0x00101000u;
    constexpr uint32_t kSjSize = 4096u;
    constexpr uint32_t kVolumeTable = 0x003ad160u;
    constexpr uint32_t kVoice0 = 0x003b0550u;
    int g_failures = 0;

    void check(bool condition, const char *test, const char *what)
    {
        if (!condition)
        {
            ++g_failures;
            std::fprintf(stderr, "FAIL %s: %s\n", test, what);
        }
    }

    void put32(std::vector<uint8_t> &ram, uint32_t address, uint32_t value)
    {
        std::memcpy(&ram[address & 0x01FFFFFFu], &value, 4u);
    }
    void put16(std::vector<uint8_t> &ram, uint32_t address, int16_t value)
    {
        std::memcpy(&ram[address & 0x01FFFFFFu], &value, 2u);
    }
    void put8(std::vector<uint8_t> &ram, uint32_t address, uint8_t value) { ram[address & 0x01FFFFFFu] = value; }
    uint32_t get32(const std::vector<uint8_t> &ram, uint32_t address)
    {
        uint32_t value;
        std::memcpy(&value, &ram[address & 0x01FFFFFFu], 4u);
        return value;
    }
    uint8_t get8(const std::vector<uint8_t> &ram, uint32_t address) { return ram[address & 0x01FFFFFFu]; }

    // A ring SJ as SJ/PS2EE 6.23 lays it out, holding <samples> of PCM at 16 bits each.
    void initRing(std::vector<uint8_t> &ram, uint32_t sj, uint32_t buffer, const std::vector<int16_t> &pcm)
    {
        for (size_t i = 0; i < pcm.size(); ++i)
            put16(ram, buffer + static_cast<uint32_t>(i * 2u), pcm[i]);
        put32(ram, kSjVtable + 0x18u, 0x001b52f8u); // SJRBF GetChunk
        put32(ram, sj + 0x00u, kSjVtable);
        const uint32_t bytes = static_cast<uint32_t>(pcm.size() * 2u);
        put32(ram, sj + 0x0cu, bytes);           // lane 1 data
        put32(ram, sj + 0x10u, kSjSize - bytes); // lane 0 room
        put32(ram, sj + 0x14u, bytes);           // lane 0 position (writer next)
        put32(ram, sj + 0x18u, 0u);              // lane 1 position (reader)
        put32(ram, sj + 0x1cu, buffer);
        put32(ram, sj + 0x20u, kSjSize);
        put32(ram, sj + 0x24u, 0u);
        put32(ram, sj + 0x28u, 0u);
        put32(ram, sj + 0x2cu, 0u);
        put32(ram, sj + 0x30u, 0u);
        put32(ram, sj + 0x34u, 0u);
    }

    void initVoice(std::vector<uint8_t> &ram, uint32_t voice, uint32_t channels, uint32_t sj0, uint32_t sj1,
                   uint32_t rate, bool play)
    {
        put8(ram, voice + 0x00u, 1u);
        put32(ram, voice + 0x04u, channels);
        put32(ram, voice + 0x18u, sj0);
        put32(ram, voice + 0x1cu, sj1);
        put32(ram, voice + 0x2cu, 0x4000u);
        put8(ram, voice + 0x30u, play ? 1u : 0u);
        put8(ram, voice + 0x32u, static_cast<uint8_t>(channels));
        put32(ram, voice + 0x34u, rate);
        put32(ram, voice + 0x3cu, 0u); // volume 0.0 dB
        put32(ram, voice + 0x44u, 0);
        put32(ram, voice + 0x48u, 0);
        put8(ram, voice + 0x5cu, 1u); // transfer on
        put8(ram, voice + 0x5du, 0u);
        put8(ram, voice + 0x5eu, 0u);
        put8(ram, voice + 0x5fu, 0u);
        put32(ram, voice + 0x60u, 0);
    }

    void initVolumeTable(std::vector<uint8_t> &ram)
    {
        for (uint32_t i = 0; i < 961u; ++i)
            put32(ram, kVolumeTable + 4u * i, 0u);
        put32(ram, kVolumeTable, 256u);
        put32(ram, kVolumeTable + 4u * 60u, 128u);
    }

    std::vector<int16_t> pattern(size_t count, int start = -12000)
    {
        std::vector<int16_t> pcm(count);
        for (size_t i = 0; i < count; ++i)
            pcm[i] = static_cast<int16_t>(start + static_cast<int>((i * 97u) % 24000u));
        return pcm;
    }

    void test48kMono()
    {
        const char *name = "48k mono";
        std::vector<uint8_t> ram(0x02000000u, 0u);
        initVolumeTable(ram);
        const std::vector<int16_t> pcm = pattern(512);
        initRing(ram, kSj, kSjBuffer, pcm);
        initVoice(ram, kVoice0, 1u, kSj, 0u, 48000u, true);

        cri_audio::Engine engine;
        engine.setGuestMemory(ram.data());
        engine.execServer();
        check(engine.getNumData(kVoice0) == 512u, name, "GetNumData after ExecServer");
        check(engine.getNumRoom(kVoice0) == 8192u - 512u, name, "GetNumRoom after ExecServer");
        check(get32(ram, kSj + 0x0cu) == 0u, name, "ring lane 1 data drained");
        check(get32(ram, kSj + 0x10u) == kSjSize, name, "ring lane 0 room restored");
        check(get32(ram, kSj + 0x18u) == 1024u, name, "ring lane 1 position advanced");
        check(get32(ram, kSj + 0x30u) == 1024u, name, "ring taken-lane-1 counter");
        check(get32(ram, kSj + 0x2cu) == 1024u, name, "ring put-lane-0 counter");

        std::vector<int16_t> out(512u * 2u);
        engine.pullMix(out.data(), 512u);
        // Pass scale for V=255, pan=0, balance=0 is 180 on both channels.
        bool ok = true;
        for (size_t i = 0; i < 512u; ++i)
        {
            const int16_t expected = static_cast<int16_t>((static_cast<int32_t>(pcm[i]) * 180) >> 8);
            if (out[i * 2u] != expected || out[i * 2u + 1u] != expected)
            {
                ok = false;
                std::fprintf(stderr, "FAIL %s: sample %zu got %d/%d expected %d\n", name, i, out[i * 2u],
                             out[i * 2u + 1u], expected);
                break;
            }
        }
        check(ok, name, "mixed output matches driver arithmetic");
    }

    void test24kDouble()
    {
        const char *name = "24k double";
        std::vector<uint8_t> ram(0x02000000u, 0u);
        initVolumeTable(ram);
        const std::vector<int16_t> pcm = pattern(256, 1000);
        initRing(ram, kSj, kSjBuffer, pcm);
        initVoice(ram, kVoice0, 1u, kSj, 0u, 24000u, true);

        cri_audio::Engine engine;
        engine.setGuestMemory(ram.data());
        engine.execServer();
        std::vector<int16_t> out(256u * 2u);
        engine.pullMix(out.data(), 256u);
        auto scaled = [](int32_t value) { return static_cast<int16_t>((value * 180) >> 8); };
        // The driver's 1:2 stream: one held 0, then for each input the midpoint and the sample itself.
        check(out[0] == scaled(0) && out[1] == scaled(0), name, "leading zero frame");
        const int16_t mid0 = static_cast<int16_t>((0 + pcm[0]) >> 1);
        check(out[2] == scaled(mid0) && out[3] == scaled(mid0), name, "first midpoint");
        check(out[4] == scaled(pcm[0]) && out[5] == scaled(pcm[0]), name, "first held sample");
    }

    void testStereoPan()
    {
        const char *name = "stereo pan";
        std::vector<uint8_t> ram(0x02000000u, 0u);
        initVolumeTable(ram);
        const uint32_t sj1 = kSj + 0x80u;
        const uint32_t buffer1 = kSjBuffer + 0x800u;
        const std::vector<int16_t> leftPcm = pattern(256, 0);
        std::vector<int16_t> rightPcm(256);
        for (size_t i = 0; i < rightPcm.size(); ++i)
            rightPcm[i] = static_cast<int16_t>(2000 - static_cast<int>(i * 3u));
        initRing(ram, kSj, kSjBuffer, leftPcm);
        initRing(ram, sj1, buffer1, rightPcm);
        initVoice(ram, kVoice0, 2u, kSj, sj1, 48000u, true);
        put32(ram, kVoice0 + 0x44u, static_cast<uint32_t>(-15)); // hard left
        put32(ram, kVoice0 + 0x48u, 15u);                        // hard right

        cri_audio::Engine engine;
        engine.setGuestMemory(ram.data());
        engine.execServer();
        check(get32(ram, kSj + 0x0cu) == 0u && get32(ram, sj1 + 0x0cu) == 0u, name, "both rings drained");
        std::vector<int16_t> out(256u * 2u);
        engine.pullMix(out.data(), 256u);
        bool ok = true;
        for (size_t i = 0; i < 256u; ++i)
        {
            if (out[i * 2u] != leftPcm[i] || out[i * 2u + 1u] != rightPcm[i])
            {
                ok = false;
                std::fprintf(stderr, "FAIL %s: frame %zu got %d/%d expected %d/%d\n", name, i, out[i * 2u],
                             out[i * 2u + 1u], leftPcm[i], rightPcm[i]);
                break;
            }
        }
        check(ok, name, "hard-left and hard-right channels");
    }

    void testTransSwAndClear()
    {
        const char *name = "trans switch/clear";
        std::vector<uint8_t> ram(0x02000000u, 0u);
        initVolumeTable(ram);
        const std::vector<int16_t> pcm = pattern(512);
        initRing(ram, kSj, kSjBuffer, pcm);
        initVoice(ram, kVoice0, 1u, kSj, 0u, 48000u, false);

        cri_audio::Engine engine;
        engine.setGuestMemory(ram.data());
        engine.setTransSw(kVoice0, 0u);
        check(get8(ram, kVoice0 + 0x5cu) == 0u && get8(ram, kVoice0 + 0x5du) == 1u, name, "off stops the voice");
        engine.setTransSw(kVoice0, 1u);
        check(get8(ram, kVoice0 + 0x5cu) == 1u, name, "on restores the transfer switch");

        engine.execServer();
        check(engine.getNumData(kVoice0) == 512u, name, "data buffered while not playing");
        put8(ram, kVoice0 + 0x5fu, 1u);
        engine.execServer();
        check(engine.getNumData(kVoice0) == 0u, name, "clear request drops the mirror");
        check(get8(ram, kVoice0 + 0x5eu) == 1u, name, "clear request is cached");
    }

    void testHdUpsamplerCounts()
    {
        const char *name = "hd upsampler counts";
        const std::vector<int16_t> in = pattern(1000, -8000);
        for (const uint32_t rate : {24000u, 22050u})
        {
            cri::RateConverter converter;
            converter.configure(rate);
            cri_audio::AdxHdUpsampler hd;
            hd.configure(rate);
            size_t pos = 0;
            bool ok = true, bound = true;
            for (int guard = 0; guard < 200; ++guard)
            {
                std::vector<int16_t> convOut(256);
                std::vector<int32_t> hdOut(256);
                size_t usedConv = 0, usedHd = 0;
                const size_t count = in.size() - pos;
                const size_t madeConv = converter.run(in.data() + pos, count, convOut.data(), 256u, usedConv);
                const size_t madeHd = hd.run(in.data() + pos, count, hdOut.data(), 256u, usedHd);
                if (madeConv != madeHd || usedConv != usedHd)
                {
                    ok = false;
                    std::fprintf(stderr, "FAIL %s: rate %u call %d made %zu/%zu used %zu/%zu\n", name, rate,
                                 guard, madeConv, madeHd, usedConv, usedHd);
                    break;
                }
                for (size_t i = 0; i < madeHd; ++i)
                    if (hdOut[i] < -cri_audio::AdxHdUpsampler::kBound ||
                        hdOut[i] > cri_audio::AdxHdUpsampler::kBound)
                        bound = false;
                pos += usedConv;
                if (madeConv == 0 && pos == in.size())
                    break;
            }
            check(ok, name, "same outputs and inputs taken as the driver converter");
            check(bound, name, "wide outputs within kBound");
        }
    }

    void testHdEngineConstant()
    {
        const char *name = "hd engine 24k constant";
        std::vector<uint8_t> ram(0x02000000u, 0u);
        initVolumeTable(ram);
        const std::vector<int16_t> pcm(1024, static_cast<int16_t>(10000));
        initRing(ram, kSj, kSjBuffer, pcm);
        initVoice(ram, kVoice0, 1u, kSj, 0u, 24000u, true);

        cri_audio::Engine engine;
        engine.setResample(true);
        engine.setGuestMemory(ram.data());
        engine.execServer();
        std::vector<int16_t> out(512u * 2u);
        engine.pullMix(out.data(), 512u);
        check(out[0] == 0 && out[1] == 0, name, "empty sinc window starts silent");
        const int32_t expected = (10000 * 180) >> 8;
        bool ok = true;
        for (size_t i = 100; i < 512u; ++i)
        {
            const int32_t d0 = out[i * 2u] - expected, d1 = out[i * 2u + 1u] - expected;
            if (d0 < -3 || d0 > 3 || d1 < -3 || d1 > 3)
            {
                ok = false;
                std::fprintf(stderr, "FAIL %s: frame %zu got %d/%d expected ~%d\n", name, i, out[i * 2u],
                             out[i * 2u + 1u], expected);
                break;
            }
        }
        check(ok, name, "constant input passes the sinc window");
    }

    void testMixWide()
    {
        const char *name = "mixWide";
        std::array<int32_t, cri::kPassSamples> a{}, b{};
        for (size_t i = 0; i < cri::kPassSamples; ++i)
        {
            a[i] = static_cast<int32_t>((i * 97u) % 20000u) - 10000;
            b[i] = static_cast<int32_t>((i * 53u) % 16000u) - 8000;
        }
        const int32_t *wide[] = {a.data(), b.data()};
        const int scales[] = {180, 90};
        std::array<int16_t, cri::kPassSamples> got{};
        cri::mixWide(wide, scales, 2u, cri::kPassSamples, got.data());
        std::array<int16_t, cri::kPassSamples> sa{}, sb{};
        for (size_t i = 0; i < cri::kPassSamples; ++i)
        {
            sa[i] = static_cast<int16_t>(a[i]);
            sb[i] = static_cast<int16_t>(b[i]);
        }
        const int16_t *narrow[] = {sa.data(), sb.data()};
        std::array<int16_t, cri::kPassSamples> expected{};
        cri::mixChannel(narrow, scales, 2u, expected.data());
        check(got == expected, name, "agrees with mixChannel on 16-bit inputs");
        std::fill(a.begin(), a.end(), static_cast<int32_t>(60000));
        std::fill(b.begin(), b.end(), static_cast<int32_t>(60000));
        const int full[] = {255, 255};
        cri::mixWide(wide, full, 2u, cri::kPassSamples, got.data());
        check(got[0] == 32767, name, "wide saturation");
    }

    void testMixerArithmetic()
    {
        const char *name = "mixer arithmetic";
        check(cri::slotScale(255, -15, 0, 0) == 255 && cri::slotScale(255, -15, 0, 1) == 0, name,
              "hard left scale");
        check(cri::slotScale(255, 15, 0, 0) == 0 && cri::slotScale(255, 15, 0, 1) == 255, name,
              "hard right scale");
        check(cri::slotScale(255, 0, 0, 0) == 180 && cri::slotScale(255, 0, 0, 1) == 180, name,
              "center scale");
        check(cri::slotScale(128, 0, 0, 0) == 90, name, "half volume scale");
        check(cri::slotScale(0, 0, 0, 0) == 0, name, "zero volume scale");

        std::array<int16_t, cri::kPassSamples> a{}, b{};
        std::fill(a.begin(), a.end(), static_cast<int16_t>(30000));
        std::fill(b.begin(), b.end(), static_cast<int16_t>(-30000));
        const int16_t *inputs[] = {a.data(), b.data()};
        const int scales[] = {255, 0};
        std::array<int16_t, cri::kPassSamples> out{};
        cri::mixChannel(inputs, scales, 2u, out.data());
        check(out[0] == 30000, name, "scale 0 adds nothing and 255 takes the sample");
        const int scales2[] = {255, 255};
        cri::mixChannel(inputs, scales2, 2u, out.data());
        check(out[0] == 0, name, "opposite samples cancel");
        std::fill(b.begin(), b.end(), static_cast<int16_t>(30000));
        cri::mixChannel(inputs, scales2, 2u, out.data());
        check(out[0] == 32767, name, "positive saturation");
        std::fill(a.begin(), a.end(), static_cast<int16_t>(-30000));
        std::fill(b.begin(), b.end(), static_cast<int16_t>(-30000));
        cri::mixChannel(inputs, scales2, 2u, out.data());
        check(out[0] == -32767, name, "negative saturation");
    }
}

int main()
{
    testMixerArithmetic();
    testMixWide();
    test48kMono();
    test24kDouble();
    testStereoPan();
    testTransSwAndClear();
    testHdUpsamplerCounts();
    testHdEngineConstant();
    if (g_failures == 0)
        std::printf("cri_audio_selftest: PASS\n");
    else
        std::printf("cri_audio_selftest: %d FAILURE(S)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
