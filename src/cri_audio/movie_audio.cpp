// Sofdec (.SFD) audio: MPEG-1 program stream demuxer + CRI ADX decoder, adapted from Tales of the Abyss's
// src/fmv/sfd.cpp and src/fmv/adx.cpp. Only the audio stream (0xC0) is decoded; video/header packets are skipped.
#include "movie_audio.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <numbers>

namespace tol::cri_audio
{
    namespace
    {
        // ---------------------------------------------------------------------------------------------
        // Sofdec program-stream demuxer (audio packets on stream 0xC0)
        // ---------------------------------------------------------------------------------------------
        constexpr uint8_t kAudioStream = 0xC0u;

        struct SfdPacket
        {
            uint8_t stream = 0;
            const uint8_t *data = nullptr;
            size_t size = 0;
        };

        class SfdDemuxer
        {
        public:
            enum class Result { Packet, NeedData, End };

            void append(const uint8_t *data, size_t size)
            {
                if (m_pos > 0u)
                {
                    m_buffer.erase(m_buffer.begin(), m_buffer.begin() + static_cast<std::ptrdiff_t>(m_pos));
                    m_pos = 0u;
                }
                m_buffer.insert(m_buffer.end(), data, data + size);
            }

            Result next(SfdPacket &packet)
            {
                for (;;)
                {
                    if (m_ended)
                        return Result::End;
                    const size_t available = m_buffer.size() - m_pos;
                    const uint8_t *p = m_buffer.data() + m_pos;
                    if (available < 4u)
                        return Result::NeedData;
                    if (p[0] != 0u || p[1] != 0u || p[2] != 1u)
                    {
                        size_t i = 1u;
                        while (i + 2u < available && !(p[i] == 0u && p[i + 1u] == 0u && p[i + 2u] == 1u))
                            ++i;
                        m_pos += i;
                        if (i + 2u >= available)
                            return Result::NeedData;
                        continue;
                    }
                    const uint8_t stream = p[3];
                    if (stream == 0xBAu) // pack header: MPEG-1 (12 bytes) or MPEG-2 (14 bytes and stuffing)
                    {
                        if (available < 14u)
                            return Result::NeedData;
                        size_t length = 0u;
                        if (p[4] >> 4u == 2u)
                            length = 12u;
                        else if (p[4] >> 6u == 1u)
                            length = 14u + (p[13] & 7u);
                        else
                            length = 4u;
                        if (available < length)
                            return Result::NeedData;
                        m_pos += length;
                        continue;
                    }
                    if (stream == 0xB9u)
                    {
                        m_pos += 4u;
                        m_ended = true;
                        return Result::End;
                    }
                    if (stream < 0xBBu)
                    {
                        m_pos += 4u;
                        continue;
                    }
                    if (available < 6u)
                        return Result::NeedData;
                    const size_t length = size_t(p[4]) << 8u | p[5];
                    if (available < 6u + length)
                        return Result::NeedData;
                    m_pos += 6u + length;
                    if (stream != kAudioStream)
                        continue; // video (0xE0), private stream 2 (0xBF), system header, padding, other
                    packet = SfdPacket{};
                    packet.stream = stream;
                    const uint8_t *body = p + 6;
                    size_t i = 0;
                    if (length >= 3u && body[0] >> 6u == 2u)
                    {
                        const size_t headerLength = body[2];
                        if (3u + headerLength > length)
                            continue;
                        i = 3u + headerLength;
                    }
                    else
                    {
                        while (i < length && i < 16u && body[i] == 0xFFu)
                            ++i;
                        if (i < length && body[i] >> 6u == 1u)
                            i += 2u;
                        if (i < length && (body[i] >> 4u == 2u || body[i] >> 4u == 3u))
                        {
                            if (i + (body[i] >> 4u == 2u ? 5u : 10u) > length)
                                continue;
                            i += body[i] >> 4u == 2u ? 5u : 10u;
                        }
                        else if (i < length && body[i] == 0x0Fu)
                        {
                            ++i;
                        }
                        if (i > length)
                            continue;
                    }
                    packet.data = body + i;
                    packet.size = length - i;
                    return Result::Packet;
                }
            }

        private:
            std::vector<uint8_t> m_buffer;
            size_t m_pos = 0u;
            bool m_ended = false;
        };

        // ---------------------------------------------------------------------------------------------
        // CRI ADX decoder (type 3, 4-bit, 18-byte frames of 32 samples per channel, CRI's rounding)
        // ---------------------------------------------------------------------------------------------
        constexpr size_t kAdxFrameBytes = 18u;
        constexpr uint32_t kAdxFrameSamples = 32u;

        uint32_t be16(const uint8_t *p) { return uint32_t(p[0]) << 8u | p[1]; }
        uint32_t be32(const uint8_t *p) { return be16(p) << 16u | be16(p + 2); }

        class AdxDecoder
        {
        public:
            enum class State { Header, Data, End, Error };

            State feed(const uint8_t *data, size_t size, std::vector<int16_t> &pcm)
            {
                if (m_state == State::End || m_state == State::Error)
                    return m_state;
                m_pending.insert(m_pending.end(), data, data + size);
                if (m_state == State::Header && !parseHeader())
                    return m_state;
                const size_t groupBytes = kAdxFrameBytes * m_channels;
                const size_t groups = m_pending.size() / groupBytes;
                decodeFrames(m_pending.data(), groups, pcm);
                m_pending.erase(m_pending.begin(),
                                m_pending.begin() + static_cast<std::ptrdiff_t>(groups * groupBytes));
                return m_state;
            }

            uint32_t rate() const { return m_rate; }
            uint32_t channels() const { return m_channels; }
            const char *error() const { return m_error; }

        private:
            bool parseHeader()
            {
                const uint8_t *h = m_pending.data();
                if (m_pending.size() < 4u)
                    return false;
                if (h[0] != 0x80u || h[1] != 0x00u)
                {
                    m_state = State::Error;
                    m_error = "no ADX header";
                    return false;
                }
                m_dataOffset = be16(h + 2) + 4u;
                if (m_dataOffset < 24u)
                {
                    m_state = State::Error;
                    m_error = "ADX header too short";
                    return false;
                }
                if (m_pending.size() < m_dataOffset)
                    return false;
                const uint32_t encoding = h[4], frameBytes = h[5], bits = h[6], channels = h[7], flags = h[19];
                m_rate = be32(h + 8);
                m_totalSamples = be32(h + 12);
                const uint32_t cutoff = be16(h + 16);
                if (encoding != 3u || frameBytes != kAdxFrameBytes || bits != 4u || channels < 1u || channels > 2u ||
                    m_rate < 8000u || m_rate > 96000u || flags != 0u)
                {
                    m_state = State::Error;
                    m_error = "unsupported ADX stream";
                    return false;
                }
                m_channels = channels;
                coefficients(cutoff, m_rate, m_c1, m_c2);
                m_pending.erase(m_pending.begin(),
                                m_pending.begin() + static_cast<std::ptrdiff_t>(m_dataOffset));
                m_state = State::Data;
                return true;
            }

            static void coefficients(uint32_t cutoff, uint32_t rate, int &c1, int &c2)
            {
                // CRI's single-precision order and rounding toward zero (cvt.w.s).
                constexpr float kTwoPi = 6.283185f;
                static_assert(std::bit_cast<uint32_t>(kTwoPi) == 0x40C90FDAu);
                const float s2 = std::sqrt(2.0f);
                const float a = s2 - std::cos(static_cast<float>(cutoff) * kTwoPi / static_cast<float>(rate));
                const float b = s2 - 1.0f;
                const float c = (a - std::sqrt((a + b) * (a - b))) / b;
                c1 = static_cast<int>((c + c) * 4096.0f);
                c2 = static_cast<int>(-c * c * 4096.0f);
            }

            void decodeFrames(const uint8_t *data, size_t groups, std::vector<int16_t> &pcm)
            {
                int16_t samples[2][kAdxFrameSamples];
                for (size_t g = 0; g < groups && m_state == State::Data; ++g)
                {
                    for (uint32_t ch = 0; ch < m_channels; ++ch)
                    {
                        const uint8_t *frame = data + (g * m_channels + ch) * kAdxFrameBytes;
                        const int raw = static_cast<int>(be16(frame));
                        if ((raw & 0x8000) != 0)
                        {
                            m_state = State::End;
                            return;
                        }
                        const int scale = raw + 1;
                        int s1 = m_history[ch][0], s2 = m_history[ch][1];
                        for (uint32_t i = 0; i < kAdxFrameSamples; ++i)
                        {
                            const uint8_t byte = frame[2u + i / 2u];
                            int d = (i & 1u) == 0u ? byte >> 4u : byte & 15u;
                            if ((d & 8) != 0)
                                d -= 16;
                            const int s0 = std::clamp(d * scale + ((m_c1 * s1 + m_c2 * s2) >> 12), -32768, 32767);
                            s2 = s1;
                            s1 = s0;
                            samples[ch][i] = static_cast<int16_t>(s0);
                        }
                        m_history[ch][0] = s1;
                        m_history[ch][1] = s2;
                    }
                    const uint64_t left = m_totalSamples != 0u ? m_totalSamples - m_decodedSamples : kAdxFrameSamples;
                    const uint32_t count = static_cast<uint32_t>(std::min<uint64_t>(kAdxFrameSamples, left));
                    for (uint32_t i = 0; i < count; ++i)
                    {
                        pcm.push_back(samples[0][i]);
                        pcm.push_back(samples[m_channels - 1u][i]);
                    }
                    m_decodedSamples += count;
                    if (m_totalSamples != 0u && m_decodedSamples >= m_totalSamples)
                        m_state = State::End;
                }
            }

            State m_state = State::Header;
            std::vector<uint8_t> m_pending;
            size_t m_dataOffset = 0;
            uint32_t m_rate = 0;
            uint32_t m_channels = 0;
            uint64_t m_totalSamples = 0;
            uint64_t m_decodedSamples = 0;
            int m_c1 = 0;
            int m_c2 = 0;
            int m_history[2][2] = {};
            const char *m_error = "";
        };

        uint32_t readLe32(const uint8_t *p)
        {
            return uint32_t(p[0]) | uint32_t(p[1]) << 8u | uint32_t(p[2]) << 16u | uint32_t(p[3]) << 24u;
        }
    }

    bool MovieAudio::load(const char *path)
    {
        if (path == nullptr || *path == '\0')
            return false;
        std::FILE *file = std::fopen(path, "rb");
        if (file == nullptr)
        {
            std::fprintf(stderr, "[movie-audio] cannot open %s\n", path);
            return false;
        }
        uint8_t head[16] = {};
        const size_t headRead = std::fread(head, 1, sizeof(head), file);
        uint64_t base = 0u, size = 0u;
        bool isAfs = false;
        if (headRead >= 16u && std::memcmp(head, "AFS\0", 4) == 0)
        {
            isAfs = true;
            base = readLe32(head + 8);
            size = readLe32(head + 12);
        }
        else
        {
            std::fseek(file, 0, SEEK_END);
            const long end = std::ftell(file);
            size = end > 0 ? static_cast<uint64_t>(end) : 0u;
        }
        if ((isAfs && base == 0u) || size == 0u)
        {
            std::fclose(file);
            std::fprintf(stderr, "[movie-audio] %s has no member 0\n", path);
            return false;
        }

        // The opening film starts with a start code; locate the member's first stream bytes if the AFS offset
        // points at its sector boundary.
        std::fseek(file, static_cast<long>(base), SEEK_SET);
        SfdDemuxer demuxer;
        AdxDecoder decoder;
        std::vector<int16_t> pcm;
        std::vector<uint8_t> chunk(256u * 1024u);
        uint64_t remaining = size;
        bool audioSeen = false;
        auto drain = [&](const uint8_t *data, size_t len)
        {
            demuxer.append(data, len);
            for (;;)
            {
                SfdPacket packet;
                const SfdDemuxer::Result result = demuxer.next(packet);
                if (result == SfdDemuxer::Result::Packet)
                {
                    if (packet.stream == kAudioStream && packet.size != 0u)
                    {
                        audioSeen = true;
                        decoder.feed(packet.data, packet.size, pcm);
                    }
                    continue;
                }
                if (result == SfdDemuxer::Result::NeedData)
                    return true;
                return false; // End
            }
        };
        while (remaining > 0u)
        {
            const size_t want = static_cast<size_t>(std::min<uint64_t>(chunk.size(), remaining));
            const size_t got = std::fread(chunk.data(), 1, want, file);
            if (got == 0u)
                break;
            remaining -= got;
            if (!drain(chunk.data(), got))
                break;
        }
        std::fclose(file);
        if (!audioSeen || pcm.empty())
        {
            std::fprintf(stderr, "[movie-audio] %s: no ADX audio decoded\n", path);
            return false;
        }
        const uint32_t audioRate = decoder.rate() != 0u ? decoder.rate() : 48000u;
        const size_t audioFrames = pcm.size() / 2u;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_pcm = std::move(pcm);
            m_rate = audioRate;
            m_pos = 0.0;
            m_loaded = true;
        }
        std::fprintf(stderr, "[movie-audio] decoded %zu frames at %u Hz from %s (%u ch)\n", audioFrames, audioRate,
                     path, decoder.channels());
        return true;
    }

    bool MovieAudio::loaded() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_loaded;
    }

    void MovieAudio::setActiveQuery(bool (*query)())
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_activeQuery = query;
    }

    void MovieAudio::setSpeed(double speed)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_speed = speed > 0.0 ? speed : 1.0;
    }

    void MovieAudio::pull(int16_t *stereo, size_t frames)
    {
        if (stereo == nullptr || frames == 0u)
            return;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_loaded || m_activeQuery == nullptr || !m_activeQuery())
        {
            m_started = false;
            m_pos = 0.0;
            return;
        }
        if (!m_started)
        {
            m_started = true;
            m_pos = 0.0;
        }
        const size_t sourceFrames = m_pcm.size() / 2u;
        const double step = (static_cast<double>(m_rate) / 48000.0) * m_speed;
        for (size_t i = 0; i < frames; ++i)
        {
            if (sourceFrames < 2u || m_pos >= static_cast<double>(sourceFrames - 1u))
            {
                m_started = false;
                return;
            }
            const size_t i0 = static_cast<size_t>(m_pos);
            const double frac = m_pos - static_cast<double>(i0);
            const int16_t *a = &m_pcm[i0 * 2u];
            const int16_t *b = &m_pcm[(i0 + 1u) * 2u];
            for (int ch = 0; ch < 2; ++ch)
            {
                const double mixed = static_cast<double>(a[ch]) * (1.0 - frac) + static_cast<double>(b[ch]) * frac;
                const int32_t out = static_cast<int32_t>(std::llround(mixed));
                const int32_t sum = static_cast<int32_t>(stereo[i * 2u + ch]) + out;
                stereo[i * 2u + ch] = static_cast<int16_t>(std::clamp(sum, -32768, 32767));
            }
            m_pos += step;
        }
    }

    uint32_t MovieAudio::rate() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_rate;
    }

    size_t MovieAudio::frameCount() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_pcm.size() / 2u;
    }

    size_t MovieAudio::nonZeroFrames() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        size_t count = 0;
        for (size_t i = 0; i + 1 < m_pcm.size(); i += 2)
            if (m_pcm[i] != 0 || m_pcm[i + 1] != 0)
                ++count;
        return count;
    }

    MovieAudio &movieAudio()
    {
        static MovieAudio instance;
        return instance;
    }
}
