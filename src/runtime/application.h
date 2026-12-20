#pragma once

#include <memory>
#include <string>

#include "context.h"

class PS2Runtime;

namespace tol
{
    class Window;

    namespace gfx
    {
        class SdlGpuBackend;
    }

    namespace ui
    {
        class Overlay;
    }
}

// Owns the launcher: parses the command line, brings up presentation and the
// PS2 runtime, loads the ELF and installs the port's hooks, then runs it.
class Application
{
public:
    Application(int argc, char **argv);
    ~Application();

    Application(const Application &) = delete;
    Application &operator=(const Application &) = delete;

    int run();

private:
    bool parseArguments(int argc, char **argv);
    bool initialize();

    void setupPresentation();
    bool setupRuntime();
    bool loadGame() const;
    void installHooks();
    void setupExecutionProbes();

    tol::Context m_context;
    std::unique_ptr<PS2Runtime> m_runtime;
#if defined(TOL_HAS_SDLGPU)
    std::unique_ptr<tol::Window> m_window;
    // Owns the window until the backend is handed to the runtime in setupRuntime().
    std::unique_ptr<tol::gfx::SdlGpuBackend> m_sdlBackend;
    // Non-owning; stays valid after m_sdlBackend is moved into the runtime.
    tol::gfx::SdlGpuBackend *m_sdlWindowBackend = nullptr;
    std::unique_ptr<tol::ui::Overlay> m_menu;
    std::string m_backendError;
#endif
    bool m_hostProfiling = false;
    int m_exitCode = 0;
};
