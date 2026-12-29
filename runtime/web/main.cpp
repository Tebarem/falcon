// The browser's program: a game, as `falcon --scene ...` runs it. Its arguments come from the page.
#include "app/engine.h"
#include "core/boot.h"

#include <SDL3/SDL_main.h>

int main(int argc, char** argv)
{
    fx::boot::mark("main");
    fx::EngineConfig config;
    if (!fx::parseEngineArgs(argc, argv, config))
        return 2;
    return fx::runEngine(config);
}
