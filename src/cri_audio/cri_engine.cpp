#include "cri_engine.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace tol::cri_audio
{
    namespace
    {
        constexpr size_t kDumpHeaderBytes = 44u;
        constexpr uint64_t kDumpHeaderPeriodFrames = 48000u * 5u;
    }

    uint32_t Engine::r32(uint32_t address) const
    {
        uint32_t value;
        std::memcpy(&value, ram(address), sizeof(value));
        return value;
    }

    int32_t Engine::s32(uint32_t address) const { return static_cast<int32_t>(r32(address)); }

    void Engine::w8(uint32_t address, uint8_t value) { *ram(address) = value; }

    void Engine::w32(uint32_t address, uint32_t value) { std::memcpy(ram(address), &value, sizeof(value)); }

    void Engine::setGuestMemory(uint8_t *rdram)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_ram = rdram;
    }

    void Engine::setResample(bool enabled)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_resample = enabled;
    }

    bool Engine::isRingSj(uint32_t sj) const
    {
        if (sj == 0u || (sj & 3u) != 0u || (sj & 0x01FFFFFFu) + 0x40u > 0x02000000u)
            return false;
        const uint32_t vtable = r32(sj);
        return vtable != 0u && (vtable & 0x01FFFFFFu) + 0x40u <= 0x02000000u &&
               r32(vtable + 0x18u) == kSjrbfGetChunk && r32(sj + 0x20u) != 0u && r32(sj + 0x20u) <= 0x100000u;
    }

    const Engine::HostVoice *Engine::findVoice(uint32_t address) const
    {
        const auto it = m_voices.find(address);
        return it == m_voices.end() ? nullptr : &it->second;
    }

    Engine::HostVoice *Engine::findVoice(uint32_t address)
    {
        const auto it = m_voices.find(address);
        return it == m_voices.end() ? nullptr : &it->second;
    }

    void Engine::clearFifos(HostVoice &voice)
    {
        for (Fifo &fifo : voice.fifo)
        {
            fifo.samples.clear();
            fifo.ring.clear();
            fifo.wide.clear();
            fifo.converter.configure(voice.rate);
            fifo.hd.configure(voice.rate);
        }
    }

    int Engine::volumeOf(int volume) const
    {
        const int index = std::clamp(-volume, 0, 999);
        return cri::voiceVolume(s32(kVolumeTable + 4u * static_cast<uint32_t>(index)));
    }

    void Engine::take(uint32_t sj, uint32_t bytes, Fifo &fifo)
    {
        const uint32_t size = r32(sj + 0x20u), buffer = r32(sj + 0x1cu);
        uint32_t position = r32(sj + 0x18u);
        for (uint32_t i = 0; i < bytes; i += 2u)
        {
            int16_t sample;
            std::memcpy(&sample, ram(buffer + (position + i) % size), sizeof(sample));
            fifo.samples.push_back(sample);
        }
        position = (position + bytes) % size;
        w32(sj + 0x18u, position);
        w32(sj + 0x0cu, r32(sj + 0x0cu) - bytes);
        w32(sj + 0x30u, r32(sj + 0x30u) + bytes);
        w32(sj + 0x10u, r32(sj + 0x10u) + bytes);
        w32(sj + 0x2cu, r32(sj + 0x2cu) + bytes);
    }

    void Engine::execServer()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_ram == nullptr)
            return;
        for (uint32_t i = 0; i < kVoiceCount; ++i)
        {
            const uint32_t address = kVoiceTable + i * kVoiceSize;
            const uint32_t channels = r32(address + 4u);
            const std::array<uint32_t, 2> sj{r32(address + 0x18u), channels > 1u ? r32(address + 0x1cu) : 0u};
            bool usable = r8(address) == 1u && (channels == 1u || channels == 2u);
            for (uint32_t ch = 0; usable && ch < channels; ++ch)
                usable = isRingSj(sj[ch]);
            if (!usable)
            {
                m_voices.erase(address);
                continue;
            }
            HostVoice *voice = findVoice(address);
            if (!voice || voice->channels != channels || voice->sj != sj)
            {
                // A new voice in the slot (PS2RNA_Create), or the first look at one.
                voice = &(m_voices[address] = HostVoice{});
                voice->channels = channels;
                voice->sj = sj;
                for (uint32_t ch = 0; ch < channels; ++ch)
                    voice->readPos[ch] = r32(sj[ch] + 0x18u);
            }
            bool moved = false; // the ring position changed under this code: a stream restart or reset
            for (uint32_t ch = 0; ch < channels; ++ch)
                moved = moved || r32(sj[ch] + 0x18u) != voice->readPos[ch];
            if (moved)
            {
                static int logged = 0;
                if (logged < 8)
                {
                    ++logged;
                    std::fprintf(stderr,
                                 "[cri-audio] voice 0x%08X: ring position changed outside the native path; "
                                 "%zu buffered samples dropped (mix frame %llu)\n",
                                 address, voice->fifo[0].samples.size() + voice->fifo[0].ring.size(),
                                 static_cast<unsigned long long>(m_dumpFrames));
                }
                clearFifos(*voice);
            }
            const bool wasPlay = voice->play;
            voice->play = r8(address + 0x30u) == 1u;
            const uint32_t rate = r32(address + 0x34u);
            voice->rate = rate != 0u ? rate : 48000u;
            voice->volume = s32(address + 0x3cu);
            for (uint32_t ch = 0; ch < channels; ++ch)
                voice->pan[ch] = s32(address + 0x44u + 4u * ch);
            if (!wasPlay && voice->play && !m_loggedVoice)
            {
                m_loggedVoice = true;
                std::fprintf(stderr,
                             "[cri-audio] first voice playing: 0x%08X, %u ch, %u Hz, volume %d (0.1 dB), "
                             "pan %d/%d\n",
                             address, channels, voice->rate, voice->volume, voice->pan[0],
                             channels > 1u ? voice->pan[1] : voice->pan[0]);
            }

            // Clear request: the driver drops the mirrors and the transfer restarts (PS2RNA command 8).
            const uint8_t clearRequest = r8(address + 0x5fu);
            if (clearRequest != r8(address + 0x5eu))
            {
                if (clearRequest != 0u)
                    clearFifos(*voice);
                w8(address + 0x5eu, clearRequest);
            }

            if (r8(address + 0x5cu) == 1u)
            {
                const uint32_t mirrorBytes = kDefaultMirrorBytes;
                uint32_t bytes = mirrorBytes;
                for (uint32_t ch = 0; ch < channels; ++ch)
                {
                    const uint32_t used = static_cast<uint32_t>(voice->fifo[ch].samples.size() * 2u);
                    const uint32_t room = mirrorBytes > used ? mirrorBytes - used : 0u;
                    bytes = std::min({bytes, r32(sj[ch] + 0x0cu), room});
                }
                bytes &= ~(kTransferAlign - 1u);
                if (bytes != 0u)
                    for (uint32_t ch = 0; ch < channels; ++ch)
                        take(sj[ch], bytes, voice->fifo[ch]);
            }
            for (uint32_t ch = 0; ch < channels; ++ch)
                voice->readPos[ch] = r32(sj[ch] + 0x18u);
        }
    }

    uint32_t Engine::getNumData(uint32_t voiceAddress)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const HostVoice *voice = findVoice(voiceAddress);
        return voice ? static_cast<uint32_t>(voice->fifo[0].samples.size()) : 0u;
    }

    uint32_t Engine::getNumRoom(uint32_t voiceAddress)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const HostVoice *voice = findVoice(voiceAddress);
        const uint32_t capacity = kDefaultMirrorBytes / 2u;
        const uint32_t used = voice ? static_cast<uint32_t>(voice->fifo[0].samples.size()) : 0u;
        return capacity - std::min(used, capacity);
    }

    void Engine::setTransSw(uint32_t voiceAddress, uint32_t on)
    {
        if (voiceAddress == 0u)
            return;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_ram == nullptr)
            return;
        if ((on & 0xFFu) == 1u)
        {
            w8(voiceAddress + 0x5cu, 1u);
        }
        else
        {
            // Off stops the channels' transfers and marks the voice stopped. The mirrors keep their data, as
            // the driver's do.
            w8(voiceAddress + 0x5du, 1u);
            w8(voiceAddress + 0x5cu, 0u);
        }
    }

    bool Engine::prepare(Fifo &fifo, uint32_t rate)
    {
        if (fifo.converter.inputRate() != rate)
            fifo.converter.configure(rate);
        if (m_resample && fifo.hd.inputRate() != rate)
        {
            fifo.hd.configure(rate);
            fifo.wide.clear();
        }
        const bool upsample = m_resample && fifo.hd.active();
        if (!upsample && !fifo.converter.mapped() && !m_warnedRate)
        {
            m_warnedRate = true;
            std::fprintf(stderr, "[cri-audio] a voice at %u Hz: the driver's converter for that ratio is not "
                                 "mapped (linear instead)\n",
                         rate);
        }
        return upsample;
    }

    size_t Engine::feed(Fifo &fifo, bool upsample)
    {
        const size_t held = upsample ? fifo.wide.size() : fifo.ring.size();
        const size_t room = kRingSamples - std::min(held, kRingSamples);
        if (room == 0u || fifo.samples.empty())
            return 0u;
        const size_t available = fifo.samples.size();
        std::vector<int16_t> in(fifo.samples.begin(), fifo.samples.begin() +
                                                        static_cast<std::ptrdiff_t>(std::min(available, room + 1u)));
        size_t used = 0u;
        if (upsample)
        {
            std::vector<int32_t> converted(room);
            const size_t made = fifo.hd.run(in.data(), in.size(), converted.data(), room, used);
            fifo.wide.insert(fifo.wide.end(), converted.begin(), converted.begin() + static_cast<std::ptrdiff_t>(made));
        }
        else
        {
            std::vector<int16_t> converted(room);
            const size_t made = fifo.converter.run(in.data(), in.size(), converted.data(), room, used);
            fifo.ring.insert(fifo.ring.end(), converted.begin(),
                             converted.begin() + static_cast<std::ptrdiff_t>(made));
        }
        return used;
    }

    bool Engine::takePass(Fifo &fifo, bool upsample, std::array<int16_t, cri::kPassSamples> &pass16,
                          std::array<int32_t, cri::kPassSamples> &pass32)
    {
        if (upsample)
        {
            if (fifo.wide.size() < cri::kPassSamples)
                return false;
            std::copy(fifo.wide.begin(), fifo.wide.begin() + cri::kPassSamples, pass32.begin());
            fifo.wide.erase(fifo.wide.begin(), fifo.wide.begin() + cri::kPassSamples);
            return true;
        }
        if (fifo.ring.size() < cri::kPassSamples)
            return false;
        std::copy(fifo.ring.begin(), fifo.ring.begin() + cri::kPassSamples, pass16.begin());
        fifo.ring.erase(fifo.ring.begin(), fifo.ring.begin() + cri::kPassSamples);
        return true;
    }

    void Engine::mixPass(std::vector<int16_t> &out)
    {
        std::vector<std::array<int16_t, cri::kPassSamples>> inputs;
        std::vector<std::array<int32_t, cri::kPassSamples>> wideInputs;
        std::vector<int> scales[2];
        for (auto &[address, voice] : m_voices)
        {
            (void)address;
            if (!voice.play)
                continue;
            const int volume = volumeOf(voice.volume);
            for (uint32_t ch = 0; ch < voice.channels; ++ch)
            {
                Fifo &fifo = voice.fifo[ch];
                const bool upsample = prepare(fifo, voice.rate);
                const size_t used = feed(fifo, upsample);
                fifo.samples.erase(fifo.samples.begin(), fifo.samples.begin() + static_cast<std::ptrdiff_t>(used));
                std::array<int16_t, cri::kPassSamples> pass16{};
                std::array<int32_t, cri::kPassSamples> pass32{};
                if (!takePass(fifo, upsample, pass16, pass32))
                    continue;
                if (upsample)
                {
                    wideInputs.push_back(pass32);
                }
                else if (m_resample)
                {
                    // Wide mode: widen 16-bit passes too, so every voice saturates in the same place.
                    std::array<int32_t, cri::kPassSamples> widened{};
                    std::copy(pass16.begin(), pass16.end(), widened.begin());
                    wideInputs.push_back(widened);
                }
                else
                {
                    inputs.push_back(pass16);
                }
                // SetOutBalance (PS2RNA 1.26) writes the pan array, not a separate driver balance field.
                for (int outputChannel = 0; outputChannel < 2; ++outputChannel)
                    scales[outputChannel].push_back(cri::slotScale(volume, voice.pan[ch], 0, outputChannel));
            }
        }
        int16_t left[cri::kPassSamples], right[cri::kPassSamples];
        if (m_resample)
        {
            std::vector<const int32_t *> pointers;
            pointers.reserve(wideInputs.size());
            for (const auto &pass : wideInputs)
                pointers.push_back(pass.data());
            cri::mixWide(pointers.data(), scales[0].data(), pointers.size(), cri::kPassSamples, left);
            cri::mixWide(pointers.data(), scales[1].data(), pointers.size(), cri::kPassSamples, right);
        }
        else
        {
            std::vector<const int16_t *> pointers;
            pointers.reserve(inputs.size());
            for (const auto &pass : inputs)
                pointers.push_back(pass.data());
            cri::mixChannel(pointers.data(), scales[0].data(), pointers.size(), left);
            cri::mixChannel(pointers.data(), scales[1].data(), pointers.size(), right);
        }
        for (size_t k = 0; k < cri::kPassSamples; ++k)
        {
            out.push_back(left[k]);
            out.push_back(right[k]);
        }
        if (!m_loggedSound)
        {
            for (size_t k = 0; k < cri::kPassSamples; ++k)
            {
                if (left[k] != 0 || right[k] != 0)
                {
                    m_loggedSound = true;
                    std::fprintf(stderr, "[cri-audio] first non-zero CRI mix at frame %llu\n",
                                 static_cast<unsigned long long>(m_dumpFrames + m_mixed.size() / 2u));
                    break;
                }
            }
        }
    }

    void Engine::writeDumpHeader()
    {
        const uint32_t dataBytes = static_cast<uint32_t>(m_dumpFrames * 4u);
        const uint32_t riff = 36u + dataBytes, fmtSize = 16u;
        const uint32_t rate = 48000u, byteRate = rate * 4u;
        const uint16_t format = 1u, channels = 2u, align = 4u, bits = 16u;
        const std::streampos at = m_dump.tellp();
        m_dump.seekp(0);
        m_dump.write("RIFF", 4).write(reinterpret_cast<const char *>(&riff), 4).write("WAVEfmt ", 8);
        m_dump.write(reinterpret_cast<const char *>(&fmtSize), 4).write(reinterpret_cast<const char *>(&format), 2);
        m_dump.write(reinterpret_cast<const char *>(&channels), 2).write(reinterpret_cast<const char *>(&rate), 4);
        m_dump.write(reinterpret_cast<const char *>(&byteRate), 4).write(reinterpret_cast<const char *>(&align), 2);
        m_dump.write(reinterpret_cast<const char *>(&bits), 2).write("data", 4);
        m_dump.write(reinterpret_cast<const char *>(&dataBytes), 4);
        if (at > static_cast<std::streampos>(kDumpHeaderBytes))
            m_dump.seekp(at);
        m_dump.flush();
    }

    void Engine::dumpFrames(const int16_t *stereo, size_t frames)
    {
        if (!m_dump.is_open())
            return;
        m_dump.write(reinterpret_cast<const char *>(stereo), static_cast<std::streamsize>(frames * 4u));
        const uint64_t before = m_dumpFrames;
        m_dumpFrames += frames;
        if (before / kDumpHeaderPeriodFrames != m_dumpFrames / kDumpHeaderPeriodFrames)
            writeDumpHeader();
    }

    size_t Engine::pullMix(int16_t *stereo, size_t frames)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        while (m_mixed.size() < frames * 2u)
        {
            std::vector<int16_t> pass;
            mixPass(pass);
            m_mixed.insert(m_mixed.end(), pass.begin(), pass.end());
        }
        std::copy(m_mixed.begin(), m_mixed.begin() + static_cast<std::ptrdiff_t>(frames * 2u), stereo);
        m_mixed.erase(m_mixed.begin(), m_mixed.begin() + static_cast<std::ptrdiff_t>(frames * 2u));
        dumpFrames(stereo, frames);
        return frames;
    }

    void Engine::openDump(const char *path)
    {
        if (path == nullptr || *path == '\0')
            return;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_dump.open(path, std::ios::binary | std::ios::trunc);
        if (m_dump)
        {
            m_dumpFrames = 0u;
            writeDumpHeader();
            m_dump.seekp(static_cast<std::streampos>(kDumpHeaderBytes));
            std::fprintf(stderr, "[cri-audio] writing the mix to %s\n", path);
        }
        else
        {
            std::fprintf(stderr, "[cri-audio] cannot write %s\n", path);
        }
    }

    Engine &engine()
    {
        static Engine instance;
        return instance;
    }
}
