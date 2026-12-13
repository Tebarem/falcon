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
#include "terrain/world_generator.h"
#include "vfx/vfx_selftest.h"

#include <SDL3/SDL_log.h>
#include <SDL3/SDL_main.h>
#include <SDL3/SDL_surface.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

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
    if (argc > 1 && std::strcmp(argv[1], "world-map") == 0) {  // (a generated world's map: terrain/world_generator.h)
        if (argc < 4) {
            std::fprintf(stderr, "usage: falcon world-map <seed> <out.png> [--size px] [--metres m-per-px] [--at x,z] [--scale k] [--start m]\n");
            return 2;
        }
        fx::WorldGenSettings ws;
        ws.seed = uint32_t(std::max(std::atoi(argv[2]), 1));
        uint32_t size = 1024;
        double metres = 32.0, cx = 0.0, cz = 0.0;
        for (int i = 4; i + 1 < argc; i += 2) {
            if (!std::strcmp(argv[i], "--size")) size = uint32_t(std::clamp(std::atoi(argv[i + 1]), 16, 8192));
            else if (!std::strcmp(argv[i], "--metres")) metres = std::max(std::atof(argv[i + 1]), 0.5);
            else if (!std::strcmp(argv[i], "--at")) std::sscanf(argv[i + 1], "%lf,%lf", &cx, &cz);
            else if (!std::strcmp(argv[i], "--scale")) ws.scale = float(std::atof(argv[i + 1]));
            else if (!std::strcmp(argv[i], "--start")) ws.startRadius = float(std::atof(argv[i + 1]));
        }
        const fx::WorldGenerator world(ws);
        for (int i = 4; i + 1 < argc; i += 2)
            if (!std::strcmp(argv[i], "--probe")) {  // what is at a point
                double x = 0, z = 0;
                std::sscanf(argv[i + 1], "%lf,%lf", &x, &z);
                const fx::WorldPoint p = world.at(x, z);
                std::printf("%.0f,%.0f: %s, height %.1f m, temperature %.2f, moisture %.2f, land %.2f, mountains %.2f\n", x, z,
                            fx::kBiomeNames[uint32_t(p.biome)], p.height, p.temperature, p.moisture, p.land, p.mountains);
            }
        std::vector<uint8_t> rgba(size_t(size) * size * 4);
        world.map(cx, cz, metres, size, size, rgba.data());
        SDL_Surface* surface = SDL_CreateSurfaceFrom(int(size), int(size), SDL_PIXELFORMAT_RGBA32, rgba.data(), int(size * 4));
        const bool ok = surface && SDL_SavePNG(surface, argv[3]);
        SDL_DestroySurface(surface);
        uint32_t counts[uint32_t(fx::Biome::Count)] = {};
        for (int k = 0; k < 4096; ++k) {  // (a coarse census of the map's biomes)
            const double x = cx + (double(k % 64) / 63.0 - 0.5) * metres * size, z = cz + (double(k / 64) / 63.0 - 0.5) * metres * size;
            ++counts[uint32_t(world.at(x, z).biome)];
        }
        std::printf("world %u: %.0f km across;", ws.seed, metres * size / 1000.0);
        for (uint32_t b = 0; b < uint32_t(fx::Biome::Count); ++b)
            std::printf(" %s %.0f%%", fx::kBiomeNames[b], 100.0 * counts[b] / 4096.0);
        std::printf("\n");
        return ok ? 0 : 1;
    }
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
                    "  falcon world-map <seed> <out.png> [--size px] [--metres m] [--at x,z]   a generated world's map\n"
                    "  falcon dmath-hash                              the deterministic math's self-hash\n");
        return 0;
    }
    fx::boot::mark("process main");
    fx::EngineConfig config;
    if (!fx::parseEngineArgs(argc, argv, config))
        return 2;
    return fx::runEngine(config);
}
