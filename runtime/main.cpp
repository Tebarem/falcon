// falcon.exe: the engine's one executable.
//   falcon                      the launcher: recent projects, New / Open project
//   falcon [options]            the game (--scene x.fpak ...; --editor for the editor)
//   falcon cook <in> <out> ...  the cooker: glTF -> .fpak (or --empty <out>)
// falcon --help lists the options.

#include "app/engine.h"
#include "assets/material_graph_cli.h"
#include "core/boot.h"
#include "core/dmath.h"
#include "core/platform.h"
#include "cook_main.h"
#include "vfx/vfx_selftest.h"

#include <SDL3/SDL_log.h>
#include <SDL3/SDL_main.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

// The log's lines as SDL's own output writes them ("WARNING: ...", "ERROR: ..."), to the error
// output whatever it is (platform::writeErrorLine).
[[maybe_unused]] void SDLCALL logLine(void*, int, SDL_LogPriority priority, const char* message)
{
    const char* prefix = priority == SDL_LOG_PRIORITY_WARN                                                ? "WARNING: "
                         : priority == SDL_LOG_PRIORITY_ERROR || priority == SDL_LOG_PRIORITY_CRITICAL ? "ERROR: "
                                                                                                      : "";
    fx::platform::writeErrorLine(std::string(prefix) + message + "\r\n");
}

}  // namespace

int main(int argc, char** argv)
{
    // (a windowed program on Windows: its output to the terminal it was started from, if any)
    bool server = false;
    for (int i = 1; i < argc; ++i)
        server = server || std::strcmp(argv[i], "--server") == 0;
    fx::platform::setupStdio(server);
#if defined(_WIN32)
    SDL_SetLogOutputFunction(&logLine, nullptr);
#endif
    if (argc > 1 && std::strcmp(argv[1], "cook") == 0)
        return cookMain(argc - 1, argv + 1);
    if (argc > 1 && std::strcmp(argv[1], "vfx-test") == 0)
        return fx::vfxSelfTest();
    if (argc > 1 && std::strcmp(argv[1], "matgraph") == 0)  // (procedural materials: assets/material_graph_cli.h)
        return fx::matgraph::matgraphMain(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "dmath-hash") == 0) {  // (the deterministic math's bits: sim_dmath_*)
        fx::dmath::setupFloatingPoint();
        std::printf("dmath self-hash %016llx\n", (unsigned long long)fx::dmath::selfHash());
        return 0;
    }
    if (argc > 1 && (std::strcmp(argv[1], "--help") == 0 || std::strcmp(argv[1], "-h") == 0)) {
        std::printf("usage:\n"
                    "  falcon                                         the launcher: open or create a project\n"
                    "  falcon --editor --project <dir> [--scene s]    the editor on a project (s: relative to it)\n"
                    "  falcon [--scene x.fpak] [--editor] [options]   run the game or the editor (docs/runtime-flags.md)\n"
                    "  falcon --preview jobs.json                     render asset previews to PNGs (engine/app/preview.h)\n"
                    "  falcon cook <in.gltf|.glb> <out.fpak> [--force] [--verify] [--threads N] [--vt-max-size N] [--graph g.json]\n"
                    "              [--library assets.gltf] [--material m.fmat] [--source-root dir] [--rocks]\n"
                    "  falcon cook --empty <out.fpak> [--rocks]       an empty scene (the built-in shapes; --rocks adds the rocks)\n"
                    "  falcon matgraph render g.fmatgraph out.png [--output slot | --node id [--port out]] [--size N] [--seed S]\n"
                    "  falcon matgraph export g.fmatgraph outDir [--name base] [--size N] [--seed S]   the maps and a .fmat\n"
                    "  falcon matgraph info g.fmatgraph               a procedural material's nodes and errors\n"
                    "  falcon matgraph nodes [--json]                 the procedural material node library\n"
                    "  falcon vfx-test                                check the particle values and components\n"
                    "  falcon dmath-hash                              the deterministic math's self-hash\n");
        return 0;
    }
    fx::boot::mark("process main");
    fx::EngineConfig config;
    if (!fx::parseEngineArgs(argc, argv, config))
        return 2;
    return fx::runEngine(config);
}
