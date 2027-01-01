#pragma once
// Host-side native CRI audio engine for Tales of Legendia, adapted from Tales of the Abyss's
// src/cri_audio/rna_native.cpp (docs/findings/013-sound-adx.md). ADXT keeps decoding into its per-channel
// ring SJs on the EE; this engine replaces PS2RNA's ExecServer and moves that PCM into host FIFOs instead of
// the IOP mirrors, then mixes the voices with the original driver's arithmetic into 48 kHz stereo.
//
// Guest layout (SLUS_212.01, PS2RNA Ver 1.26 / SJ/PS2EE 6.23), verified in Ghidra:
//   voices             16 x 0x64 bytes at 0x003b0550
//   voice fields       +0x00 active, +0x04 channels, +0x08 mirror objects, +0x10 SIF DMA objects,
//                      +0x18 ring SJs, +0x20 driver voice, +0x2c mirror bytes, +0x30 play switch,
//                      +0x32 channels (sent), +0x34 sample rate, +0x38 sent rate cache,
//                      +0x3c volume (0.1 dB, 0..-999), +0x40 sent volume cache, +0x44 pan per channel,
//                      +0x4c sent pan cache, +0x5c transfer switch, +0x5d stopped, +0x5e sent clear cache,
//                      +0x5f clear request, +0x60 balance (cache for GetOutBalance; SetOutBalance also
//                      writes the pan array, which is what the driver actually receives)
//   ring SJ (SJRBF)    +0x0c data (lane 1), +0x10 room (lane 0), +0x14 / +0x18 lane positions,
//                      +0x1c buffer, +0x20 size, +0x24 extra bytes, +0x28 / +0x30 taken from lane 0 / 1,
//                      +0x2c / +0x34 put to lane 0 / 1; vtable +0x18 is GetChunk (0x001b52f8)
//   volume table       961 u32 at 0x003ad160 (0.1 dB attenuation -> 0..256)
#include <array>
#include <cstdint>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <vector>

#include "cri_mixer.h"
#include "adx_hd_upsampler.h"

namespace tol::cri_audio
{
    class Engine
    {
    public:
        // The EE's main RAM (32 MiB). Every guest access goes through it.
        void setGuestMemory(uint8_t *rdram);

        // Sub-48 kHz voices: 32-tap sinc upsampler instead of the driver's midpoint/linear converter. Default off;
        // cri_audio.cpp turns it on unless TOL_CRI_RESAMPLE=off/linear.
        void setResample(bool enabled);

        // PS2RNA_ExecServer (0x001b43e0): move ring PCM into the host voices and refresh mix parameters.
        void execServer();

        // PS2RNA_GetNumData (0x001b41c0) / GetNumRoom (0x001b4158): channel 0's mirror accounting.
        uint32_t getNumData(uint32_t voiceAddress);
        uint32_t getNumRoom(uint32_t voiceAddress);

        // PS2RNA_SetTransSw (0x001b3f30): transfer on/off (off marks the voice stopped).
        void setTransSw(uint32_t voiceAddress, uint32_t on);

        // Mixed stereo frames at 48 kHz. Adds nothing to the guest; caller mixes/plays them.
        size_t pullMix(int16_t *stereo, size_t frames);

        // TOL_CRI_AUDIO_DUMP=<file.wav>: keep what pullMix produced.
        void openDump(const char *path);

    private:
        struct Fifo
        {
            std::deque<int16_t> samples; // the mirror: sent, not yet converted
            cri::RateConverter converter;
            std::deque<int16_t> ring;    // converted, for the mixer
            AdxHdUpsampler hd;           // wide upsampler for sub-48 kHz voices
            std::deque<int32_t> wide;
        };

        struct HostVoice
        {
            uint32_t channels = 0u;
            std::array<uint32_t, 2> sj{};
            std::array<uint32_t, 2> readPos{}; // lane 1's position after the last take
            std::array<Fifo, 2> fifo;
            bool play = false;
            uint32_t rate = 48000u;
            int volume = 0;
            std::array<int, 2> pan{};
        };

        static constexpr uint32_t kVoiceTable = 0x003b0550u;
        static constexpr uint32_t kVoiceSize = 0x64u;
        static constexpr uint32_t kVoiceCount = 16u;
        static constexpr uint32_t kSjrbfGetChunk = 0x001b52f8u;
        static constexpr uint32_t kVolumeTable = 0x003ad160u;
        static constexpr uint32_t kDefaultMirrorBytes = 0x4000u;
        static constexpr uint32_t kTransferAlign = 0x40u;
        static constexpr size_t kRingSamples = 0x200u;

        uint8_t *ram(uint32_t address) const { return m_ram + (address & 0x01FFFFFFu); }
        uint8_t r8(uint32_t address) const { return *ram(address); }
        uint32_t r32(uint32_t address) const;
        int32_t s32(uint32_t address) const;
        void w8(uint32_t address, uint8_t value);
        void w32(uint32_t address, uint32_t value);

        bool isRingSj(uint32_t sj) const;
        const HostVoice *findVoice(uint32_t address) const;
        HostVoice *findVoice(uint32_t address);
        static void clearFifos(HostVoice &voice);
        void take(uint32_t sj, uint32_t bytes, Fifo &fifo);
        int volumeOf(int volume) const;
        bool prepare(Fifo &fifo, uint32_t rate);
        size_t feed(Fifo &fifo, bool upsample);
        bool takePass(Fifo &fifo, bool upsample, std::array<int16_t, cri::kPassSamples> &pass16,
                      std::array<int32_t, cri::kPassSamples> &pass32);
        void mixPass(std::vector<int16_t> &out);
        void writeDumpHeader();
        void dumpFrames(const int16_t *stereo, size_t frames);

        mutable std::mutex m_mutex;
        uint8_t *m_ram = nullptr;
        std::map<uint32_t, HostVoice> m_voices;
        std::deque<int16_t> m_mixed;
        bool m_resample = false;
        bool m_warnedRate = false;
        bool m_loggedVoice = false;
        bool m_loggedSound = false;
        std::ofstream m_dump;
        uint64_t m_dumpFrames = 0u;
    };

    Engine &engine();
}
