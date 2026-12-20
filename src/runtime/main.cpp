// TOL_LINK_GENERATED enables the game launcher. Without it, the executable
// reports its version so the project can build without a game dump.

#include <cstdio>

#ifndef TOL_VERSION
#define TOL_VERSION "0.0.0-dev"
#endif

#if defined(TOL_LINK_GENERATED)

#include "application.h"

int main(int argc, char **argv)
{
    Application app(argc, argv);
    return app.run();
}

#else // !TOL_LINK_GENERATED

int main(int /*argc*/, char ** /*argv*/)
{
    std::printf("TOLRecomp %s - runtime stub "
               "(configure with -DTOL_LINK_GENERATED=ON to link the recompiled game)\n",
               TOL_VERSION);
    return 0;
}

#endif
