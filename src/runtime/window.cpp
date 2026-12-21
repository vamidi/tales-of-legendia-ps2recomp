#include "window.h"

#include <algorithm>
#include "runtime/tol_env.h"
#include <cstdlib>

#include <SDL3/SDL_video.h>
#include <ui/ui_settings.h>

#include "gfx/backends/sdlgpu/sdlgpu_backend.h"
#include "runtime/ps2_pad_host.h"

using namespace tol;

std::pair<uint32_t, uint32_t> Window::initialSize(const ui::Settings &settings) const
{
    SDL_Rect usable{0, 0, 1280, 960};
    SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable);
    const uint32_t maxW = static_cast<uint32_t>(std::max(usable.w, 320));
    const uint32_t maxH = static_cast<uint32_t>(std::max(usable.h, 240));
    uint32_t width = (settings.windowWidth >= 320)
                         ? static_cast<uint32_t>(settings.windowWidth)
                         : static_cast<uint32_t>(std::max(448.0f, usable.h * 0.8f)) * 16u / 9u;
    uint32_t height = width * 9u / 16u;
    if (width > maxW)
    {
        width = maxW;
        height = width * 9u / 16u;
    }
    if (height > maxH)
    {
        height = maxH;
        width = height * 16u / 9u;
    }
    if (height < 240u)
    {
        height = 240u;
        width = height * 16u / 9u;
    }
    return {width, height};
}

Window::OpenResult Window::open(gfx::SdlGpuBackend &backend, const ui::Settings &settings, std::string &error)
{
    m_open = false;

    // Allow renderer comparisons using the runtime's presenter.
    if (const char *noWindow = tol::env::cstr("TOL_GFX_NO_WINDOW"); noWindow != nullptr && *noWindow != '\0')
    {
        return OpenResult::Disabled;
    }

    const auto [width, height] = initialSize(settings);
    if (!backend.openWindow("Tales of Legendia", width, height, error))
    {
        return OpenResult::Failed;
    }

    m_open = true;
    return OpenResult::Opened;
}

bool Window::pumpPresenter(void *userData)
{
    auto *backend = static_cast<gfx::SdlGpuBackend *>(userData);
    if (!backend->pumpEvents())
    {
        return false;
    }
    uint32_t held = 0u;
    uint32_t pressed = 0u;
    uint32_t sticks = 0u;
    backend->hostPadState(held, pressed, sticks);
    ps2PadPublishHostState(held, pressed, sticks);
    return true;
}
