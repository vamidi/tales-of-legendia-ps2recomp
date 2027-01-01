#pragma once
// Movie audio (Sofdec opening film): the ADX audio stream from MOVIE.AFS member 0, decoded on the host and
// mixed into the port's output while the host movie is playing. Independent of the video decode path: the
// module only reads the same movie file and the shared hostMovieActive flag, never touches rendering.
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace tol::cri_audio
{
    class MovieAudio
    {
    public:
        // Decodes all audio of an AFS archive's member 0 (or a raw .sfd file). Safe to call on a worker thread;
        // pull() stays silent until it finishes.
        bool load(const char *path);
        bool loaded() const;

        // Query deciding when the host movie is on screen; when it turns false the playback restarts from 0.
        void setActiveQuery(bool (*query)());

        // Playback speed multiplier (TOL_HOST_MOVIE_SPEED); 1.0 is normal speed.
        void setSpeed(double speed);

        // Adds the next stereo frames (48 kHz) into <stereo>, saturating. Silence while inactive or not loaded.
        void pull(int16_t *stereo, size_t frames);

        uint32_t rate() const;
        size_t frameCount() const;
        size_t nonZeroFrames() const;

    private:
        mutable std::mutex m_mutex;
        std::vector<int16_t> m_pcm; // interleaved stereo
        uint32_t m_rate = 48000u;
        double m_pos = 0.0;
        double m_speed = 1.0;
        bool (*m_activeQuery)() = nullptr;
        bool m_loaded = false;
        bool m_started = false;
    };

    MovieAudio &movieAudio();
}
