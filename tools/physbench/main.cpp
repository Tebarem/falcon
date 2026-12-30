// Headless GPU physics benchmark & cross-GPU determinism verifier (links box3d directly).
// Usage:
//   falcon_physbench [--verify-dmath] [--bodies N] [--mode spheres|mixed|frozen90]
//                    [--steps S] [--verify-repeat] [--verify-rollback K] [--print-hash]

#include "physics/gpu/gpu_device.h"
#include "physics/gpu/gpu_world.h"
#include "physics/rollback/physics_snapshot.h"

#include <TaskScheduler.h>
#include <box3d/box3d.h>

#if defined(FALCON_PORTABLE_PHYSICS)
#include <SDL3/SDL.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

enki::TaskScheduler g_scheduler;

struct Box3DTask final : enki::ITaskSet {
    b3TaskCallback* fn = nullptr;
    void* ctx = nullptr;
    void ExecuteRange(enki::TaskSetPartition, uint32_t) override
    {
        fn(ctx);
    }
};

struct TaskPool {
    Box3DTask tasks[256];
    int used = 0;
};
TaskPool g_taskPool;

void* enqueueTask(b3TaskCallback* task, void* taskContext, void* userContext, b3TaskType)
{
    auto* pool = static_cast<TaskPool*>(userContext);
    if (pool->used >= 256) {
        task(taskContext);
        return nullptr;
    }
    Box3DTask& t = pool->tasks[pool->used++];
    t.fn = task;
    t.ctx = taskContext;
    t.m_SetSize = 1;
    t.m_MinRange = 1;
    t.m_Priority = enki::TASK_PRIORITY_HIGH;
    g_scheduler.AddTaskSetToPipe(&t);
    return &t;
}

void finishTask(void* userTask, void*)
{
    if (userTask)
        g_scheduler.WaitforTask(static_cast<enki::ITaskSet*>(userTask));
}

uint32_t rngNext(uint32_t& s)
{
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

float rngUnit(uint32_t& s)
{
    return float(rngNext(s) & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

// Compute a deterministic FNV/Mix64 hash over body transforms/velocities on the CPU.
uint64_t hashBodiesCpu(const std::vector<b3BodyId>& bodies)
{
    auto canon = [](float v) -> uint32_t {
        if (v == 0.0f)
            return 0u;
        uint32_t u;
        std::memcpy(&u, &v, 4);
        return u;
    };
    auto mix = [](uint64_t h, uint32_t x) -> uint64_t {
        h ^= uint64_t(x);
        h *= 0x100000001B3ull;
        h ^= h >> 31;
        return h;
    };
    uint64_t h = 0xCBF29CE484222325ull;
    for (b3BodyId id : bodies) {
        const b3Pos p = b3Body_GetPosition(id);
        const b3Quat q = b3Body_GetRotation(id);
        const b3Vec3 v = b3Body_GetLinearVelocity(id);
        const b3Vec3 w = b3Body_GetAngularVelocity(id);
        h = mix(h, canon(float(p.x)));
        h = mix(h, canon(float(p.y)));
        h = mix(h, canon(float(p.z)));
        h = mix(h, canon(q.v.x));
        h = mix(h, canon(q.v.y));
        h = mix(h, canon(q.v.z));
        h = mix(h, canon(q.s));
        h = mix(h, canon(v.x));
        h = mix(h, canon(v.y));
        h = mix(h, canon(v.z));
        h = mix(h, canon(w.x));
        h = mix(h, canon(w.y));
        h = mix(h, canon(w.z));
    }
    return h;
}

struct RunConfig {
    bool verifyDmath = false;
    bool verifyRepeat = false;
    bool printHash = false;
    bool noWarm = false;
    int bodies = 0;
    int steps = 120;
    int rollbackK = 0;
    std::string mode = "mixed";
    std::string dumpBodiesPath;
};

struct RunResult {
    uint64_t hash = 0;
    double avgGpuMs = 0.0;
    double avgCpuMs = 0.0;
    double avgStepMs = 0.0;
    int lastContacts = 0;
    int lastSolved = 0;
    std::string deviceName;
};

RunResult runSimulation(const RunConfig& cfg, bool verbose)
{
    RunResult res;
    b3WorldDef wd = b3DefaultWorldDef();
    wd.gravity = {0.0f, -9.81f, 0.0f};
    wd.workerCount = int(g_scheduler.GetNumTaskThreads());
    wd.enqueueTask = &enqueueTask;
    wd.finishTask = &finishTask;
    wd.userTaskContext = &g_taskPool;
    b3WorldId world = b3CreateWorld(&wd);
    if (cfg.noWarm)
        b3World_EnableWarmStarting(world, false);

    char err[256] = {};
    if (!b3World_EnableGpu(world, 0, err, sizeof(err))) {
        std::fprintf(stderr, "physbench: failed to enable GPU physics: %s\n", err);
        b3DestroyWorld(world);
        std::exit(2);
    }

    // Large static floor slab (box hull).
    {
        b3BodyDef bd = b3DefaultBodyDef();
        bd.type = b3_staticBody;
        bd.position = {0.0f, -1.0f, 0.0f};
        b3BodyId ground = b3CreateBody(world, &bd);
        const b3BoxHull boxHull = b3MakeBoxHull(1000.0f, 1.0f, 1000.0f);
        b3ShapeDef sd = b3DefaultShapeDef();
        sd.baseMaterial.friction = 0.5f;
        b3CreateHullShape(ground, &sd, &boxHull.base);
    }

    const int count = cfg.bodies;
    std::vector<b3BodyId> ids;
    ids.reserve(size_t(count));

    const bool allSpheres = cfg.mode == "spheres";
    const bool frozen90 = cfg.mode == "frozen90";
    const int frozenCount = frozen90 ? (count * 9) / 10 : 0;

    const b3BoxHull unitBox = b3MakeBoxHull(0.28f, 0.25f, 0.28f);
    b3ShapeDef sdBox = b3DefaultShapeDef();
    sdBox.baseMaterial.friction = 0.5f;
    b3ShapeDef sdSphere = b3DefaultShapeDef();
    sdSphere.baseMaterial.friction = 0.5f;
    const b3Sphere sphere = {{0.0f, 0.0f, 0.0f}, 0.28f};

    const int side = std::max(1, int(std::ceil(std::cbrt(double(count) * 0.5))));
    const float spacing = 0.65f;
    uint32_t rng = 0xC0FFEE42u;

    for (int i = 0; i < count; ++i) {
        const int ix = i % side;
        const int iz = (i / side) % side;
        const int iy = i / (side * side);
        b3BodyDef bd = b3DefaultBodyDef();
        bd.type = b3_dynamicBody;
        const float jx = (rngUnit(rng) - 0.5f) * 0.08f;
        const float jz = (rngUnit(rng) - 0.5f) * 0.08f;
        const bool inFrozen = i < frozenCount;
        bd.position = {(float(ix) - 0.5f * float(side)) * spacing + jx,
                       inFrozen ? (0.3f + float(iy) * 0.58f) : (2.0f + float(iy) * spacing),
                       (float(iz) - 0.5f * float(side)) * spacing + jz};
        if (inFrozen) {
            bd.isAwake = true;
        } else {
            bd.linearVelocity = {0.0f, -2.0f, 0.0f};
        }
        b3BodyId body = b3CreateBody(world, &bd);
        if (allSpheres || (i & 1) == 0)
            b3CreateSphereShape(body, &sdSphere, &sphere);
        else
            b3CreateHullShape(body, &sdBox, &unitBox.base);
        ids.push_back(body);
    }

    // Optional warmup for frozen90 mode so 90% settle/freeze before timing.
    const int warmup = frozen90 ? 60 : 5;
    double sumGpuMs = 0.0, sumStepMs = 0.0;
    int timedSteps = 0;
    const int totalSteps = warmup + cfg.steps;

    std::vector<fxPhysicsSnapshot*> snaps;
    std::vector<uint64_t> hashes;
    if (cfg.rollbackK > 0) {
        snaps.resize(size_t(cfg.rollbackK + 2), nullptr);
        hashes.resize(size_t(cfg.rollbackK + 2), 0);
    }
    int rollbackChecks = 0, rollbackMismatches = 0;

    for (int s = 0; s < totalSteps; ++s) {
        g_taskPool.used = 0;
        const auto t0 = std::chrono::steady_clock::now();
        b3World_Step(world, 1.0f / 60.0f, 4);
        const auto t1 = std::chrono::steady_clock::now();
        const double stepMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const b3GpuStats gs = b3World_GetGpuStats(world);
        if (res.deviceName.empty())
            res.deviceName = gs.device;
        double gpuMs = 0.0;
        for (int m = 0; m < gs.markCount; ++m)
            gpuMs += gs.markMs[m];
        if (s >= warmup) {
            sumGpuMs += gpuMs;
            sumStepMs += stepMs;
            timedSteps += 1;
            res.lastContacts = gs.gpuContacts;
            res.lastSolved = gs.solved;
        }
        if (cfg.rollbackK > 0) {
            const int slot = s % int(snaps.size());
            if (!snaps[slot])
                snaps[slot] = fxCreatePhysicsSnapshot();
            fxCapturePhysics(world, snaps[slot]);
            hashes[slot] = hashBodiesCpu(ids);
            if (s >= warmup && s >= cfg.rollbackK) {
                const int back = (s - cfg.rollbackK) % int(snaps.size());
                if (fxRestorePhysics(world, snaps[back])) {
                    for (int r = s - cfg.rollbackK + 1; r <= s; ++r) {
                        g_taskPool.used = 0;
                        b3World_Step(world, 1.0f / 60.0f, 4);
                    }
                    const uint64_t reHash = hashBodiesCpu(ids);
                    rollbackChecks += 1;
                    if (reHash != hashes[slot]) {
                        rollbackMismatches += 1;
                        if (rollbackMismatches == 1)
                            std::fprintf(stderr, "physbench: rollback MISMATCH at step %d (%016llx != %016llx)\n", s,
                                         (unsigned long long)reHash, (unsigned long long)hashes[slot]);
                    }
                }
            }
        }
    }

    for (fxPhysicsSnapshot* snap : snaps)
        if (snap)
            fxDestroyPhysicsSnapshot(world, snap);

    res.avgGpuMs = timedSteps ? sumGpuMs / timedSteps : 0.0;
    res.avgStepMs = timedSteps ? sumStepMs / timedSteps : 0.0;
    res.avgCpuMs = std::max(0.0, res.avgStepMs - res.avgGpuMs);
    res.hash = hashBodiesCpu(ids);

    if (!cfg.dumpBodiesPath.empty()) {
        FILE* f = std::fopen(cfg.dumpBodiesPath.c_str(), "wb");
        if (f) {
            for (size_t i = 0; i < ids.size(); ++i) {
                const b3Pos p = b3Body_GetPosition(ids[i]);
                const b3Quat q = b3Body_GetRotation(ids[i]);
                const b3Vec3 v = b3Body_GetLinearVelocity(ids[i]);
                const b3Vec3 w = b3Body_GetAngularVelocity(ids[i]);
                const float vals[13] = {float(p.x), float(p.y), float(p.z), q.v.x, q.v.y, q.v.z, q.s,
                                        v.x, v.y, v.z, w.x, w.y, w.z};
                std::fwrite(vals, sizeof(float), 13, f);
            }
            std::fclose(f);
        }
    }

    if (verbose) {
        std::printf("physbench: device=\"%s\" bodies=%d mode=%s steps=%d contacts=%d solved=%d "
                    "gpu=%.3fms cpu=%.3fms total=%.3fms\n",
                    res.deviceName.c_str(), count, cfg.mode.c_str(), cfg.steps, res.lastContacts, res.lastSolved,
                    res.avgGpuMs, res.avgCpuMs, res.avgStepMs);
        if (cfg.rollbackK > 0)
            std::printf("physbench: rollback checks=%d mismatches=%d\n", rollbackChecks, rollbackMismatches);
    }

    b3DestroyWorld(world);
    if (cfg.rollbackK > 0 && rollbackMismatches > 0)
        std::exit(3);
    return res;
}

}  // namespace

int main(int argc, char** argv)
{
    RunConfig cfg;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--verify-dmath") cfg.verifyDmath = true;
        else if (arg == "--verify-repeat") cfg.verifyRepeat = true;
        else if (arg == "--print-hash") cfg.printHash = true;
        else if (arg == "--no-warm") cfg.noWarm = true;
        else if (arg == "--bodies" && i + 1 < argc) cfg.bodies = std::atoi(argv[++i]);
        else if (arg == "--steps" && i + 1 < argc) cfg.steps = std::atoi(argv[++i]);
        else if (arg == "--mode" && i + 1 < argc) cfg.mode = argv[++i];
        else if (arg == "--dump-bodies" && i + 1 < argc) cfg.dumpBodiesPath = argv[++i];
        else if (arg == "--verify-rollback" && i + 1 < argc) cfg.rollbackK = std::atoi(argv[++i]);
        else {
            std::fprintf(stderr, "unknown option: %s\n", arg.c_str());
            return 2;
        }
    }

#if defined(FALCON_PORTABLE_PHYSICS)
    SDL_Init(SDL_INIT_VIDEO);
    SDL_GPUDevice* sdlGpu = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_MSL, false, "vulkan");
    if (!sdlGpu) {
        std::fprintf(stderr, "physbench: SDL_CreateGPUDevice failed: %s\n", SDL_GetError());
        return 2;
    }
    gpuUseDeviceOf(sdlGpu);
#endif

    enki::TaskSchedulerConfig tsCfg;
    tsCfg.numTaskThreadsToCreate = 4;
    g_scheduler.Initialize(tsCfg);

    int exitCode = 0;
    if (cfg.verifyDmath) {
        char err[256] = {};
        GpuDevice* dev = b3CreateGpuDevice(err, sizeof(err));
        if (!dev) {
            std::fprintf(stderr, "physbench: b3CreateGpuDevice failed: %s\n", err);
            exitCode = 2;
        } else {
            const uint64_t h1 = b3GpuRunDetMathTest(dev);
            const uint64_t h2 = b3GpuRunDetMathTest(dev);
            std::printf("dmath_hash=%016llx (%s)\n", (unsigned long long)h1, gpuDeviceName(dev));
            b3DestroyGpuDevice(dev);
            if (h1 == 0 || h1 != h2) {
                std::fprintf(stderr, "physbench: dmath self-test FAILED (h1=%016llx h2=%016llx)\n",
                             (unsigned long long)h1, (unsigned long long)h2);
                exitCode = 1;
            }
        }
    }

    if (exitCode == 0 && cfg.bodies > 0) {
        const RunResult r1 = runSimulation(cfg, true);
        if (cfg.printHash)
            std::printf("state_hash=%016llx\n", (unsigned long long)r1.hash);
        if (cfg.verifyRepeat) {
            const RunResult r2 = runSimulation(cfg, false);
            if (r1.hash != r2.hash) {
                std::fprintf(stderr, "physbench: repeat determinism FAILED (%016llx != %016llx)\n",
                             (unsigned long long)r1.hash, (unsigned long long)r2.hash);
                exitCode = 1;
            } else {
                std::printf("physbench: repeat determinism PASS (%016llx)\n", (unsigned long long)r1.hash);
            }
        }
    }

    g_scheduler.WaitforAllAndShutdown();
#if defined(FALCON_PORTABLE_PHYSICS)
    gpuUseDeviceOf(nullptr);
    SDL_DestroyGPUDevice(sdlGpu);
    SDL_Quit();
#endif
    return exitCode;
}
