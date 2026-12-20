#pragma once

#include <cstdint>
#include <string>
#include <utility>

namespace tol
{
    namespace ui
    {
        struct Settings;
    }

    namespace gfx
    {
        class SdlGpuBackend;
    }

    // The host window owned by the SDL GPU backend: picks the initial 16:9
    // size from the saved settings, opens (or deliberately skips) the native
    // window, and feeds its input back to the guest pads while open.
    class Window
    {
    public:
        enum class OpenResult
        {
            Opened,   // native window is up; present through it
            Disabled, // TOL_GFX_NO_WINDOW: present through the runtime
            Failed,   // SDL could not create the window; present through the runtime
        };

        // The window is always 16:9 (the mainstream widescreen shape), sized from the player's last width or
        // most of the desktop. A saved size that is not 16:9 (or a fresh install) is snapped to 16:9.
        std::pair<uint32_t, uint32_t> initialSize(const ui::Settings &settings) const;

        // Opens the native window for the backend unless TOL_GFX_NO_WINDOW asks
        // to present through the runtime instead.
        OpenResult open(gfx::SdlGpuBackend &backend, const ui::Settings &settings, std::string &error);

        bool isOpen() const { return m_open; }

        // Publish input after presenting when SDL owns the window. Registered
        // as the runtime's external presenter while the native window is open.
        static bool pumpPresenter(void *userData);

    private:
        bool m_open = false;
    };
}
