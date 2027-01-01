#pragma once
// CRI_ADX_Driver's mixer arithmetic, adapted from Tales of the Abyss's ps2x/iop/cri_mixer.h for Tales of
// Legendia. Everything here gives the original driver's results bit for bit.
#include <cstddef>
#include <cstdint>

namespace tol::cri
{
    inline constexpr size_t kPassSamples = 256u; // one mixer pass per output channel
    inline constexpr int kMaxVolume = 255;       // a voice's volume V and a slot's scale, 0..255

    // A voice's volume V from the EE's 0.1 dB table entry, clamped to 0..255.
    int voiceVolume(int tableValue);

    // The scale of one output channel (0 left, 1 right) of a voice channel's mixer slot: V times the pan and
    // balance tables' entries (both -15..15) over 255 * 255, rounded half up.
    int slotScale(int volume, int pan, int balance, int outputChannel);

    // The driver's sample-rate converter between a voice channel's mirror and its mixer ring: the same output
    // stream as the driver for 1:1, 1:2 (the midpoint then the sample; the stream starts with one 0) and any
    // other upsampling ratio (linear, a Q15 phase stepping by (in << 15) / out after both rates are halved to
    // 0x8000 or less).
    class RateConverter
    {
    public:
        void configure(uint32_t inputRate, uint32_t outputRate = 48000u);
        bool mapped() const { return m_mapped; }
        uint32_t inputRate() const { return m_inputRate; }
        // Up to <room> samples out of <input> (count samples); <consumed> says how many inputs it took.
        size_t run(const int16_t *input, size_t count, int16_t *out, size_t room, size_t &consumed);

    private:
        enum class Kind { Copy, Double, Linear } m_kind = Kind::Copy;
        uint32_t m_inputRate = 48000u;
        bool m_mapped = true;
        int32_t m_step = 0, m_phase = 0, m_previous = 0, m_held = 0;
        bool m_holding = false;
    };

    // One output channel of a pass: the sum of each input's samples times its scale, shifted right by 8
    // (arithmetic, per term; a scale of 255 adds the samples as they are), saturated to -0x7fff..0x7fff.
    void mixChannel(const int16_t *const *inputs, const int *scales, size_t count, int16_t *out);

    // The same mix on wide (upsampler) inputs: the saturation happens after the slot's scale, on the sum.
    // Equal to mixChannel on 16-bit inputs.
    void mixWide(const int32_t *const *inputs, const int *scales, size_t count, size_t samples, int16_t *out);
}
