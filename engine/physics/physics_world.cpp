#include "physics/physics_world.h"

#include "assets/scene_pak.h"
#include "core/dmath.h"
#include "core/jobs.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/profile.h"
#include "scene/scene.h"
#include "terrain/terrain.h"
#include "water/water_system.h"

#if defined(BOX3D_GPU)
#include "physics/gpu/gpu_device.h"
#include "physics/gpu/gpu_world.h"
#endif

#if defined(__EMSCRIPTEN__)
#include <emscripten/threading.h>
#endif

#include <TaskScheduler.h>
#include <box3d/collision.h>

#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cfloat>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>

// Box3D internals (box3d/src, compiled as C into its static library): the world behind an id and
// the hash of its bodies' state that its recorder checks replays with.
extern "C" {
struct b3World;
b3World* b3GetWorldFromId(b3WorldId id);
uint64_t b3HashWorldState(b3World* world);
}

namespace fx {

namespace {

// Collision layers (Collider.layer, .ignore): a shape's category is its layer's bit; the scene's
// ground, cooked colliders and spawned bodies are on layer 0.
constexpr uint64_t kLayer0 = 1;
b3Filter layerFilter(uint32_t layer, uint32_t ignore)
{
    b3Filter f = b3DefaultShapeDef().filter;
    f.categoryBits = uint64_t(1) << (layer & 31u);
    f.maskBits = ~uint64_t(ignore);
    return f;
}

// A shape's owner as its user data (ContactOwner in the top 2 bits).
void* ownerData(ContactOwner kind, uint64_t id) { return reinterpret_cast<void*>((uint64_t(kind) << 62) | (id & ((uint64_t(1) << 62) - 1))); }
// Few: on this thread alone.
template <class F>
void forEach(uint32_t count, uint32_t atOnce, const F& f)
{
    if (count <= atOnce) {
        for (uint32_t i = 0; i < count; ++i)
            f(i);
        return;
    }
    enki::TaskSet task(count, [&f](enki::TaskSetPartition range, uint32_t) {
        for (uint32_t i = range.start; i < range.end; ++i)
            f(i);
    });
    task.m_MinRange = atOnce;
    jobs::scheduler().AddTaskSetToPipe(&task);
    jobs::scheduler().WaitforTask(&task, enki::TASK_PRIORITY_HIGH);  // (no long job meanwhile)
}

constexpr float kSlowestMotion = 0.1f;  // (collectMotions) m/s

uint64_t contactKey(b3ContactId c) { return (uint64_t(uint32_t(c.index1)) << 32) | uint64_t(c.generation); }
uint64_t bodyKey(b3BodyId b) { return (uint64_t(uint32_t(b.index1)) << 32) | uint64_t(b.generation); }
uint64_t pairKey(b3ShapeId a, b3ShapeId b)
{
    const uint32_t x = uint32_t(a.index1), y = uint32_t(b.index1);
    return x < y ? (uint64_t(x) << 32) | y : (uint64_t(y) << 32) | x;
}

// Box3D task callbacks on enkiTS. Box3D enqueues at most B3_MAX_TASKS per step and waits for
// all of them before b3World_Step returns, so a per-step pool of task objects suffices.
struct Box3dTask : enki::ITaskSet {
    b3TaskCallback* fn = nullptr;
    void* context = nullptr;
    uint32_t name = 0;  // profiler zone: Box3D's task name
    void ExecuteRange(enki::TaskSetPartition, uint32_t) override
    {
        const profiler::ScopedZone zone(name);
        fn(context);
    }
};

struct TaskPool {
    Box3dTask tasks[B3_MAX_TASKS];
    std::atomic<int> count{0};
    // A background step's come after a frame's own, before the long ones (builds).
    enki::TaskPriority priority = enki::TASK_PRIORITY_HIGH;
};

TaskPool g_tasks;

void* enqueueTask(b3TaskCallback* task, void* taskContext, void* userContext, b3TaskType taskType)
{
    auto* pool = static_cast<TaskPool*>(userContext);
    const int i = pool->count.fetch_add(1);
    if (i >= B3_MAX_TASKS) {
        task(taskContext);  // out of task objects: run inline
        return nullptr;
    }
    Box3dTask& t = pool->tasks[i];
    t.fn = task;
    t.context = taskContext;
    t.name = profiler::intern(b3GetTaskTypeName(taskType), profiler::Category::Physics);
    t.m_Priority = pool->priority;
    jobs::scheduler().AddTaskSetToPipe(&t);
    return &t;
}

void finishTask(void* userTask, void*)
{
    auto* task = static_cast<Box3dTask*>(userTask);
    jobs::scheduler().WaitforTask(task, task->m_Priority);
}

// Box3D warnings (possibly from worker threads), each distinct message logged once.
void logBox3d(const char* message)
{
    static std::mutex mutex;
    static std::unordered_set<std::string> seen;
    std::lock_guard<std::mutex> lock(mutex);
    if (seen.insert(message).second)
        FX_WARN("box3d: %s (further repeats not logged)", message);
}

b3Vec3 v3(float3 v) { return {v.x, v.y, v.z}; }
float3 f3(b3Vec3 v) { return {v.x, v.y, v.z}; }

// Deterministic PCG-style hash for pile layouts and colours.
uint32_t hash(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}
float unit(uint32_t x) { return float(hash(x) & 0xffffff) / float(0x1000000); }

uint32_t packTint(float r, float g, float b)
{
    auto c = [](float v) { return uint32_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
    return c(r) | c(g) << 8 | c(b) << 16 | 0xffu << 24;
}

// Saturated, well-separated colours (linear).
uint32_t paletteTint(uint32_t i)
{
    static const float kPalette[][3] = {{0.80f, 0.10f, 0.08f}, {0.95f, 0.55f, 0.05f}, {0.95f, 0.85f, 0.10f},
                                        {0.15f, 0.60f, 0.15f}, {0.05f, 0.35f, 0.80f}, {0.45f, 0.15f, 0.70f},
                                        {0.90f, 0.90f, 0.88f}, {0.10f, 0.10f, 0.11f}};
    const float* c = kPalette[i % (sizeof(kPalette) / sizeof(kPalette[0]))];
    return packTint(c[0], c[1], c[2]);
}

}  // namespace

// Runs steps in the background. A thread of its own, not a job: whoever waits for a job may run any other
// one meanwhile, and the main thread would then do the whole step.
struct PhysicsWorld::StepThread {
    std::function<void()> step;
    std::mutex mutex;
    std::condition_variable wake;
    bool begin = false, quit = false;
    std::atomic<uint32_t> busy{0};
    std::atomic<int> ready{0};  // 1: a thread of the job system (it gives Box3D's tasks to it), -1: it has no room for one
    std::thread thread;

    explicit StepThread(std::function<void()> f) : step(std::move(f)), thread([this] { run(); })
    {
        ready.wait(0);
    }
    ~StepThread()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            quit = true;
        }
        wake.notify_one();
        thread.join();
    }
    void launch()
    {
        busy.store(true);
        {
            std::lock_guard<std::mutex> lock(mutex);
            begin = true;
        }
        wake.notify_one();
    }
    void run()
    {
        dmath::setupFloatingPoint();
        profiler::nameThread("Physics step");
        platform::setThreadName("Physics step");
        const bool registered = jobs::scheduler().RegisterExternalTaskThread();
        ready.store(registered ? 1 : -1);
        ready.notify_all();
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait(lock, [this] { return begin || quit; });
                if (!begin)
                    break;
                begin = false;
            }
            step();
            busy.store(false);
            busy.notify_all();
#if defined(__EMSCRIPTEN__)
            emscripten_futex_wake(&busy, INT_MAX);
#if defined(BOX3D_GPU)
            gpuWakeYielding();
#endif
#endif
        }
        if (registered)
            jobs::scheduler().DeRegisterExternalTaskThread();
    }
};

// The GPU's device and pipelines, made meanwhile.
struct PhysicsWorld::GpuMaking {
    std::atomic<bool> done{false};
    char error[256] = "";
#if defined(BOX3D_GPU)
    ::GpuDevice* device = nullptr;
    std::thread thread{[this] {
        platform::setThreadName("GPU physics start");
        device = b3CreateGpuDevice(error, sizeof(error));
        done.store(true);
    }};
    ::GpuDevice* take()  // (waits for it)
    {
#if defined(__EMSCRIPTEN__)
        while (!done.load())
            gpuYield(4.0f);  // (it needs this thread, and the browser)
#endif
        if (thread.joinable())
            thread.join();
        return std::exchange(device, nullptr);
    }
    ~GpuMaking() { b3DestroyGpuDevice(take()); }
#endif
};

PhysicsWorld::PhysicsWorld() = default;
PhysicsWorld::~PhysicsWorld() = default;

// A spawned body's shape. With the rolling resistance and the turning's damping piles come to rest and sleep.
static constexpr float kPieceDamping = 0.1f;
static b3ShapeDef pieceShape()
{
    b3ShapeDef sd = b3DefaultShapeDef();
    sd.density = 500.0f;  // kg/m^3, wood-like
    sd.baseMaterial.friction = 0.6f;
    sd.baseMaterial.restitution = 0.15f;
    sd.baseMaterial.rollingResistance = 0.05f;
    sd.enableHitEvents = true;
    sd.enableSensorEvents = true;  // (triggers see it)
    sd.filter.categoryBits = kLayer0;
    return sd;
}

void PhysicsWorld::waitForStep() const
{
    if (!stepThread_)
        return;
    if (stepThread_->busy.load()) {
        FX_ZONE_CAT("PhysicsWorld::settle", Physics);
        const uint64_t t0 = SDL_GetTicksNS();
#if defined(BOX3D_GPU)
        if (gpuMade_)
            b3World_HurryGpu(world_);
#if defined(__EMSCRIPTEN__)
        while (gpuMade_ && stepThread_->busy.load())
            gpuYield(4.0f);
#endif
#endif
#if defined(__EMSCRIPTEN__)
        while (stepThread_->busy.load())  // (std::atomic's own wait sleeps for up to 8 ms at a time here, and looks)
            emscripten_futex_wait(&stepThread_->busy, 1, 1.0);
#endif
        stepThread_->busy.wait(1);
        waitedMs_.fetch_add(double(SDL_GetTicksNS() - t0) * 1e-6);
    }
    takeWoken(wakingNow_);
}

void PhysicsWorld::settle() const
{
    waitForStep();
    if (waking_.empty() && blasts_.empty())
        return;
    const std::vector<Kick> kicks = kicksOf(blasts_);
    blasts_.clear();
    wake(waking_, kicks);
    for (const Waking& w : waking_)  // (lastMotion: no step moved them yet, and they don't lie still)
        if (w.index != kNoBody)
            bodies_[w.index].touched = launch_ + 1;
    takeWoken(waking_);
}

// Bodies made since know their Box3D body from here on. (One whose place was taken since then: that one ends it.)
void PhysicsWorld::takeWoken(std::vector<Waking>& bodies) const
{
    for (const Waking& w : bodies) {
        if (!w.piece || w.index == kNoBody)
            continue;
        if (Body& b = bodies_[w.index]; b.live && b.serial == w.serial)
            b.id = w.id;
        const uint32_t at = bodies_[w.index].waking;
        if (&bodies != &waking_ && at < waking_.size() && waking_[at].index == w.index && B3_IS_NULL(waking_[at].id))
            waking_[at].id = w.id;
    }
    bodies.clear();
}

// Whom blasts reach, and how: each body its own way and speed, the same for the same blast, from where it is.
std::vector<PhysicsWorld::Kick> PhysicsWorld::kicksOf(const std::vector<Blast>& blasts) const
{
    std::vector<Kick> kicks;
    constexpr uint32_t kBlock = 2048;
    std::vector<std::vector<Kick>> found((bodies_.size() + kBlock - 1) / kBlock);
    for (const Blast& blast : blasts) {
        forEach(uint32_t(found.size()), 1, [&](uint32_t block) {
            found[block].clear();
            for (uint32_t i = block * kBlock; i < std::min<size_t>(size_t(block + 1) * kBlock, bodies_.size()); ++i) {
                const Body& b = bodies_[i];
                if (!b.live || b.hidden)
                    continue;
                const float3 way = float3{float(b.curr.p.x), float(b.curr.p.y), float(b.curr.p.z)} - blast.center;
                const float d2 = dot(way, way);
                if (d2 > blast.radius * blast.radius)
                    continue;
                const float d = std::max(std::sqrt(d2), 0.3f);
                const float3 any = {unit(i * 3 + 1) * 2.0f - 1.0f, unit(i * 3 + 2) * 2.0f - 1.0f, unit(i * 3 + 3) * 2.0f - 1.0f};
                const float3 out = way * (1.0f / d) + float3{0.0f, 0.25f, 0.0f} + any * 0.22f;
                const float speed = blast.speed * std::max(1.0f - d / (blast.radius * 1.1f), 0.05f) * (0.55f + 0.9f * unit(i * 7 + 5));
                const bool waking = b.waking < waking_.size() && waking_[b.waking].index == i && waking_[b.waking].piece;
                found[block].push_back({waking ? b.waking : kNoBody, b.id, v3(out * speed), v3(any * std::min(1.0f + speed * 0.5f, 9.0f))});
            }
        });
        for (const std::vector<Kick>& some : found)
            kicks.insert(kicks.end(), some.begin(), some.end());
    }
    return kicks;
}

// (On the step's thread while the frames go on: it reads and writes nothing of this world's but Box3D's.)
void PhysicsWorld::wake(std::vector<Waking>& bodies, const std::vector<Kick>& kicks) const
{
    FX_ZONE_CAT("PhysicsWorld::wake", Physics);
    for (Waking& w : bodies) {
        if (w.piece) {
            if (b3Body_IsValid(w.id))  // (what was in its place)
                b3DestroyBody(w.id);
            w.id = b3_nullBodyId;
            if (w.index == kNoBody)
                continue;
            b3BodyDef bd = b3DefaultBodyDef();
            bd.type = b3_dynamicBody;
            bd.position = w.at.p;
            bd.rotation = w.at.q;
            bd.linearVelocity = w.v;
            bd.angularVelocity = w.w;
            bd.userData = reinterpret_cast<void*>(uintptr_t(w.index));
            bd.angularDamping = kPieceDamping;
            w.id = b3CreateBody(world_, &bd);
            b3ShapeDef sd = pieceShape();
            sd.baseMaterial.restitution = 0.0f;  // (rubble doesn't hop: it lies still sooner, and the solver has a round less)
            const b3BoxHull box = b3MakeBoxHull(w.half.x, w.half.y, w.half.z);
            b3Shape_SetUserData(b3CreateHullShape(w.id, &sd, &box.base), ownerData(ContactOwner::Entity, w.entity));
            continue;
        }
        if (w.index == kNoBody || !b3Body_IsValid(w.id))  // (disabled again meanwhile, or gone)
            continue;
        if (w.off) {
            b3Body_Disable(w.id);
            continue;
        }
        b3Body_Enable(w.id);
        if (w.linear)
            b3Body_SetLinearVelocity(w.id, w.v);
        if (w.angular)
            b3Body_SetAngularVelocity(w.id, w.w);
    }
    for (const Kick& k : kicks) {
        const b3BodyId id = k.made < bodies.size() ? bodies[k.made].id : k.id;
        if (!b3Body_IsValid(id))
            continue;
        const b3Vec3 v = b3Body_GetLinearVelocity(id);
        b3Body_SetLinearVelocity(id, {v.x + k.push.x, v.y + k.push.y, v.z + k.push.z});
        b3Body_SetAngularVelocity(id, k.turn);
    }
}

PhysicsWorld::Waking* PhysicsWorld::wakingOf(uint32_t index)
{
    const uint32_t at = bodies_[index].waking;
    return at < waking_.size() && waking_[at].index == index ? &waking_[at] : nullptr;
}

bool PhysicsWorld::init(ScenePak& pak, Scene& scene, const PhysicsConfig& config)
{
    FX_ZONE_CAT("PhysicsWorld::init", Physics);
    b3SetLogFcn(logBox3d);
    const uint64_t t0 = SDL_GetTicksNS();
    scene_ = &scene;
    b3WorldDef def = b3DefaultWorldDef();
    def.gravity = {0.0f, -9.81f, 0.0f};
    def.workerCount = config.workers ? std::min(config.workers, jobs::threadCount()) : jobs::threadCount();
    def.enqueueTask = enqueueTask;
    def.finishTask = finishTask;
    def.userTaskContext = &g_tasks;
    world_ = b3CreateWorld(&def);
    if (b3World_IsValid(world_))
        b3World_SetHitEventThreshold(world_, 0.3f);  // (soft taps sound too)
    if (!b3World_IsValid(world_)) {
        FX_ERROR("physics: cannot create the Box3D world");
        return false;
    }
    totalMs_ = 0.0;
    gpuMade_ = behind_ = false;
    background_ = config.background;
    pace_ = config.paced;
    gravity_ = {def.gravity.x, def.gravity.y, def.gravity.z};
    gpuLater_ = config.gpuContacts;
    if (config.gpuContacts >= 0 && config.gpuNow)
        setGpuContacts(config.gpuContacts);

    // Static collision: one static body per cooked instance whose mesh has a collider. The
    // instance matrix is split into a rotation (body) and a signed scale (mesh shape).
    const fpak::Header& h = pak.header();
    killY_ = h.boundsMin[1] - 20.0f;
    pak_ = &pak;
    for (uint32_t i = 0; i < pak.cookedInstanceCount(); ++i) {
        const fpak::InstanceGpu& inst = pak.instances()[i];
        const b3MeshData* mesh = pak.staticCollider(inst.mesh);
        if (!mesh || (inst.flags & fpak::kInstanceHidden))  // hidden: deleted in the editor
            continue;
        const b3BodyId body = createStaticBody(inst.mesh, inst.world, ownerData(ContactOwner::Instance, i));
        if (!b3Body_IsValid(body))
            continue;
        staticBodies_.push_back(body);
        cookedStatic_[i] = body;
        ++staticShapes_;
    }

    // Joints to the world hang from this.
    b3BodyDef anchor = b3DefaultBodyDef();
    worldAnchor_ = b3CreateBody(world_, &anchor);
    // While the game runs, an entity's body follows its components: set or removed (a script, the
    // Inspector), it is built again at the next step.
    const auto changed = [this](flecs::entity e) {
        if (entityBodiesBuilt_ && !writingBodyId_)
            dirtyBodies_.push_back(e.id());
    };
    bodyObserver_ = scene.world().observer<const PhysicsBody>().event(flecs::OnSet).event(flecs::OnRemove).each(
        [changed](flecs::entity e, const PhysicsBody&) { changed(e); });
    colliderObserver_ = scene.world().observer<const Collider>().event(flecs::OnSet).event(flecs::OnRemove).each(
        [changed](flecs::entity e, const Collider&) { changed(e); });

    // Dynamic pools: half boxes, half spheres, on the built-in meshes.
    const uint32_t spheres = config.maxSpheres < 0 ? config.maxBodies / 2 : std::min(uint32_t(config.maxSpheres), config.maxBodies);
    const uint32_t sizes[2] = {std::max(config.maxBodies - spheres, 1u), std::max(spheres, 1u)};
    const uint32_t meshes[2] = {h.builtinMeshes[uint32_t(fpak::Builtin::Cube)], h.builtinMeshes[uint32_t(fpak::Builtin::Sphere)]};
    for (int p = 0; p < 2; ++p) {
        pools_[p].mesh = meshes[p];
        pools_[p].capacity = sizes[p];
        pools_[p].firstSlot = pak.addInstancePool(meshes[p], sizes[p]);
        pools_[p].bodyOfSlot.assign(sizes[p], -1);
    }
    bodies_.reserve(size_t(sizes[0]) + sizes[1]);  // (all: the step's thread writes the ids of those it makes)
    FX_INFO("physics: %u static shapes, pools of %u boxes + %u spheres, %u workers (%.1f ms)", staticShapes_, sizes[0],
            sizes[1], def.workerCount, double(SDL_GetTicksNS() - t0) * 1e-6);
    return true;
}

// A 3x4 world matrix as a rotation and a signed scale (a mirror flips x). False: degenerate.
static bool splitWorld(const float world[3][4], b3Quat& rotation, float s[3])
{
    float3 axis[3];
    for (int c = 0; c < 3; ++c) {
        axis[c] = {world[0][c], world[1][c], world[2][c]};
        s[c] = length(axis[c]);
    }
    if (s[0] <= 0.0f || s[1] <= 0.0f || s[2] <= 0.0f)
        return false;
    if (dot(axis[0], cross(axis[1], axis[2])) < 0.0f)
        s[0] = -s[0];
    b3Matrix3 rot = {v3(axis[0] * (1.0f / s[0])), v3(axis[1] * (1.0f / s[1])), v3(axis[2] * (1.0f / s[2]))};
    rotation = b3MakeQuatFromMatrix(&rot);
    return true;
}

b3BodyId PhysicsWorld::createStaticBody(uint32_t mesh, const float world[3][4], void* owner)
{
    ++staticRevision_;  // (rollback: what was kept has no such body)
    dropKept();
    const b3MeshData* collider = pak_->staticCollider(mesh);
    const uint32_t* builtins = pak_->header().builtinMeshes;
    const bool cube = mesh == builtins[uint32_t(fpak::Builtin::Cube)], sphere = mesh == builtins[uint32_t(fpak::Builtin::Sphere)];
    if (!collider && !cube && !sphere)
        return {};
    float s[3];
    b3BodyDef bd = b3DefaultBodyDef();
    if (!splitWorld(world, bd.rotation, s))
        return {};
    bd.type = b3_staticBody;
    bd.position = {world[0][3], world[1][3], world[2][3]};
    const b3BodyId body = b3CreateBody(world_, &bd);
    b3ShapeDef shapeDef = b3DefaultShapeDef();
    shapeDef.filter.categoryBits = kLayer0;
    shapeDef.baseMaterial.friction = 0.6f;
    shapeDef.userData = owner ? owner : ownerData(ContactOwner::Ground, 0);
    if (collider) {
        b3CreateMeshShape(body, &shapeDef, collider, {s[0], s[1], s[2]});
    } else if (cube) {  // the built-in unit cube and sphere have no triangle collider: their shapes
        const b3BoxHull box = b3MakeBoxHull(0.5f * std::fabs(s[0]), 0.5f * s[1], 0.5f * s[2]);
        b3CreateHullShape(body, &shapeDef, &box.base);
    } else {
        const b3Sphere ball = {{0.0f, 0.0f, 0.0f}, 0.5f * std::max({std::fabs(s[0]), s[1], s[2]})};
        b3CreateSphereShape(body, &shapeDef, &ball);
    }
    return body;
}

void PhysicsWorld::syncScatter(const std::vector<ScatterCellBodies>& added, const std::vector<uint64_t>& removed)
{
    FX_ZONE_CAT("PhysicsWorld::syncScatter", Physics);
    if (!valid() || (added.empty() && removed.empty()))
        return;
    settle();
    auto drop = [&](uint64_t cell) {
        const auto it = scatterCells_.find(cell);
        if (it == scatterCells_.end())
            return;
        for (b3BodyId b : it->second)
            if (b3Body_IsValid(b)) {
                b3ShapeId shape;
                if (b3Body_GetShapes(b, &shape, 1) == 1)
                    if (const uint64_t id = uint64_t(reinterpret_cast<uintptr_t>(b3Shape_GetUserData(shape))) & ((uint64_t(1) << 62) - 1))
                        scatterFree_.push_back(uint32_t(id - 1));
                b3DestroyBody(b);
            }
        scatterCells_.erase(it);
    };
    ++staticRevision_;
    dropKept();
    for (uint64_t cell : removed)
        drop(cell);
    for (const ScatterCellBodies& c : added) {
        drop(c.cell);
        std::vector<b3BodyId>& bodies = scatterCells_[c.cell];
        for (const ScatterBody& b : c.bodies) {
            uint32_t index;
            if (!scatterFree_.empty()) {
                index = scatterFree_.back();
                scatterFree_.pop_back();
                scatterBodies_[index] = b;
            } else {
                index = uint32_t(scatterBodies_.size());
                scatterBodies_.push_back(b);
            }
            if (const b3BodyId id = createStaticBody(b.mesh, b.world, ownerData(ContactOwner::Ground, 1 + uint64_t(index))); b3Body_IsValid(id))
                bodies.push_back(id);
            else
                scatterFree_.push_back(index);
        }
    }
}

bool PhysicsWorld::scatterBody(const ContactSide& side, ScatterBody& out) const
{
    if (side.kind != ContactOwner::Ground || side.id == 0 || side.id > scatterBodies_.size())
        return false;
    out = scatterBodies_[size_t(side.id - 1)];
    return true;
}

void PhysicsWorld::dropTerrainTile(TerrainTile& t)
{
    if (t.data)
        settle();
    if (b3Body_IsValid(t.body)) {
        ++staticRevision_;
        dropKept();  // (kept states point at its height field)
    }
    if (b3Body_IsValid(t.body))
        b3DestroyBody(t.body);  // before its height field: the shape points into it
    if (t.data)
        b3DestroyHeightField(t.data);
    t = {};
}

void PhysicsWorld::syncTerrain(const Terrain* terrain, float3 focus, float radius, bool rebuild)
{
    syncTerrain(terrain, std::span<const float3>(&focus, 1), radius, rebuild);
}

void PhysicsWorld::syncTerrain(const Terrain* terrain, std::span<const float3> foci, float radius, bool rebuild)
{
    FX_ZONE_CAT("PhysicsWorld::syncTerrain", Physics);
    if (!valid())
        return;
    if (terrain != terrain_ || !terrain || !terrain->valid() ||
        terrainTiles_.size() != size_t(terrain->tilesPerSide()) * terrain->tilesPerSide()) {
        for (TerrainTile& t : terrainTiles_)
            dropTerrainTile(t);
        terrainTiles_.clear();
        terrain_ = terrain && terrain->valid() ? terrain : nullptr;
        if (!terrain_)
            return;
        terrainTiles_.resize(size_t(terrain_->tilesPerSide()) * terrain_->tilesPerSide());
        terrainRevision_ = terrain_->revision();
        terrainSeenX_ = terrain_->windowTileX();
        terrainSeenZ_ = terrain_->windowTileZ();
        killY_ = std::min(killY_, terrain_->settings().heightMin - 20.0f);
    }
    // Tiles whose shape changed (heights or holes; paint doesn't matter) go stale. An edit on a
    // shared edge touches both tiles.
    const uint32_t T = terrain_->tilesPerSide();
    // An endless window slid: the tiles' bodies stand at world positions, so they move to their
    // new slots (those now outside go).
    if (int64_t dx, dz; terrain_->windowMoved(terrainSeenX_, terrainSeenZ_, dx, dz)) {
        std::vector<TerrainTile> moved(terrainTiles_.size());
        for (uint32_t tz = 0; tz < T; ++tz)
            for (uint32_t tx = 0; tx < T; ++tx) {
                TerrainTile& t = terrainTiles_[tz * T + tx];
                const int64_t nx = int64_t(tx) - dx, nz = int64_t(tz) - dz;
                if (nx >= 0 && nz >= 0 && nx < int64_t(T) && nz < int64_t(T))
                    std::swap(moved[size_t(nz) * T + size_t(nx)], t);
                else
                    dropTerrainTile(t);
            }
        terrainTiles_.swap(moved);
    }
    std::vector<TerrainChange> changed;
    const bool all = !terrain_->changesSince(terrainRevision_, changed, true);
    terrainRevision_ = terrain_->revision();
    for (const TerrainChange& c : changed) {
        if (!(c.kinds & (terrain::kChangeHeights | terrain::kChangeHoles)))
            continue;
        const TerrainRect& r = c.rect;
        const uint32_t tx0 = r.x0 > 0 ? uint32_t(r.x0 - 1) / terrain::kTileQuads : 0;
        const uint32_t tz0 = r.z0 > 0 ? uint32_t(r.z0 - 1) / terrain::kTileQuads : 0;
        for (uint32_t tz = tz0; tz <= std::min(uint32_t(r.z1) / terrain::kTileQuads, T - 1); ++tz)
            for (uint32_t tx = tx0; tx <= std::min(uint32_t(r.x1) / terrain::kTileQuads, T - 1); ++tx) {
                terrainTiles_[tz * T + tx].stale = true;
                terrainTiles_[tz * T + tx].build.reset();  // (read before the change)
            }
    }
    if (all)
        for (TerrainTile& t : terrainTiles_)
            t.build.reset();
    const TerrainSettings& s = terrain_->settings();
    const float tileSize = float(terrain::kTileQuads) * s.spacing;
    b3ShapeDef shapeDef = b3DefaultShapeDef();
    shapeDef.filter.categoryBits = kLayer0;
    shapeDef.baseMaterial.friction = 0.6f;
    // Its layers as surface materials (user material: the layer + 1, which contacts report).
    b3SurfaceMaterial layerMaterials[terrain::kMaxLayers];
    for (uint32_t l = 0; l < terrain::kMaxLayers; ++l) {
        layerMaterials[l] = shapeDef.baseMaterial;
        layerMaterials[l].userMaterialId = l + 1;
    }
    shapeDef.materials = layerMaterials;
    shapeDef.materialCount = int(terrain::kMaxLayers);
    shapeDef.userData = ownerData(ContactOwner::Ground, 0);
    // Tiles to (re)build, nearest first: those near a focus now, the others a few a frame (each
    // is a couple of milliseconds, and a row of them comes in at once as a focus moves on).
    std::vector<std::pair<float, uint32_t>> build;
    for (uint32_t tz = 0; tz < T; ++tz)
        for (uint32_t tx = 0; tx < T; ++tx) {
            TerrainTile& t = terrainTiles_[tz * T + tx];
            t.stale = t.stale || all;
            const float x0 = s.originX + float(tx) * tileSize, z0 = s.originZ + float(tz) * tileSize;
            float d = FLT_MAX;
            for (const float3& focus : foci) {
                const float dx = std::max({x0 - focus.x, 0.0f, focus.x - (x0 + tileSize)});
                const float dz = std::max({z0 - focus.z, 0.0f, focus.z - (z0 + tileSize)});
                d = std::min(d, std::sqrt(dx * dx + dz * dz));
            }
            const bool wanted = d <= radius && terrain_->tileResident(tx, tz);
            if (!wanted) {
                if (t.data)
                    dropTerrainTile(t);
                t.build.reset();
                continue;
            }
            if (t.data && !(t.stale && rebuild))
                continue;
            build.push_back({d, tz * T + tx});
        }
    std::sort(build.begin(), build.end());
    constexpr float kNear = 128.0f;
    constexpr uint32_t kFarPerFrame = 2;
    const bool first = std::none_of(terrainTiles_.begin(), terrainTiles_.end(), [](const TerrainTile& t) { return t.data != nullptr; });
    // Those attached now (near ones, a few far ones: the first time all), their height fields made
    // side by side on the job threads; the next few far ones begun for later frames.
    constexpr uint32_t kAhead = 4;
    std::vector<uint32_t> now;
    uint32_t far = 0;
    for (const auto& [d, index] : build) {
        const bool later = !first && d > kNear && far++ >= kFarPerFrame;
        if (later && far > kFarPerFrame + kAhead)
            break;
        startTileBuild(index);
        if (!later)
            now.push_back(index);
    }
    if (!now.empty())
        settle();
    for (const uint32_t index : now) {
        const uint32_t tx = index % T, tz = index / T;
        TerrainTile& t = terrainTiles_[index];
        const float x0 = s.originX + float(tx) * tileSize, z0 = s.originZ + float(tz) * tileSize;
        const std::shared_ptr<TileBuild> made = std::move(t.build);
        dropTerrainTile(t);
        t.data = made->take();
        b3BodyDef bd = b3DefaultBodyDef();
        bd.type = b3_staticBody;
        bd.position = {x0, 0.0f, z0};
        ++staticRevision_;  // (rollback: what was kept has no such tile)
        dropKept();
        t.body = b3CreateBody(world_, &bd);
        b3CreateHeightFieldShape(t.body, &shapeDef, t.data);
        t.stale = false;
    }
}

PhysicsWorld::TileBuild::~TileBuild()
{
    if (task)
        jobs::scheduler().WaitforTask(task.get());
    if (data)
        b3DestroyHeightField(data);
}

b3HeightFieldData* PhysicsWorld::TileBuild::take()
{
    if (task) {
        jobs::scheduler().WaitforTask(task.get());
        task.reset();
    }
    b3HeightFieldData* out = data;
    data = nullptr;
    return out;
}

PhysicsWorld::TileBuild& PhysicsWorld::startTileBuild(uint32_t index)
{
    TerrainTile& t = terrainTiles_[index];
    if (t.build)
        return *t.build;
    t.build = std::make_shared<TileBuild>();
    TileBuild& b = *t.build;
    const uint32_t T = terrain_->tilesPerSide(), tx = index % T, tz = index / T;
    const TerrainSettings& s = terrain_->settings();
    // The tile's samples, quantized like the terrain itself (same range): identical heights.
    const TerrainRect rect = {int32_t(tx * terrain::kTileQuads), int32_t(tz * terrain::kTileQuads),
                              int32_t((tx + 1) * terrain::kTileQuads), int32_t((tz + 1) * terrain::kTileQuads)};
    terrain_->read(rect, b.heights);
    // Holes: a cell is cut where its minimum corner's sample says so.
    std::vector<uint32_t> materials;
    terrain_->readMaterials(rect, materials);
    // Each cell's layer (the stronger of its minimum corner's two), or a hole.
    b.cells.resize(size_t(terrain::kTileQuads) * terrain::kTileQuads);
    for (uint32_t z = 0; z < terrain::kTileQuads; ++z)
        for (uint32_t x = 0; x < terrain::kTileQuads; ++x) {
            const uint32_t m = materials[z * terrain::kTileSamples + x];
            const uint32_t layer = terrain::materialWeightB(m) > 127 ? terrain::materialB(m) : terrain::materialA(m);
            b.cells[z * terrain::kTileQuads + x] = (m & terrain::kHole) ? B3_HEIGHT_FIELD_HOLE
                                                                         : uint8_t(std::min(layer, terrain::kMaxLayers - 1));
        }
    b.def.heights = b.heights.data();
    b.def.materialIndices = b.cells.data();
    b.def.scale = {s.spacing, 1.0f, s.spacing};
    b.def.countX = int(terrain::kTileSamples);
    b.def.countZ = int(terrain::kTileSamples);
    b.def.globalMinimumHeight = s.heightMin;
    b.def.globalMaximumHeight = s.heightMax;
    TileBuild* p = &b;
    b.task = std::make_unique<enki::TaskSet>(1, [p](enki::TaskSetPartition, uint32_t) {
        FX_ZONE_CAT("Terrain height field", Physics);
        p->data = b3CreateHeightField(&p->def);
    });
    jobs::scheduler().AddTaskSetToPipe(b.task.get());
    return b;
}

void PhysicsWorld::addEntityBody(flecs::entity e, const PhysicsBody* body, const Collider& collider, int32_t reuse)
{
    settle();
    const WorldTransform* t = e.try_get<WorldTransform>();
    if (!t)
        return;
    const float(*world)[4] = rows3x4(t->rows);
    EntityBody eb;
    eb.entity = e;
    float s[3];
    b3BodyDef bd = b3DefaultBodyDef();
    if (!splitWorld(world, bd.rotation, s))
        return;
    eb.scale = {s[0], s[1], s[2]};
    moversStale_ = true;
    eb.dynamic = body && !(body->flags & 1u);
    eb.kinematic = body && (body->flags & 1u);
    bd.type = eb.dynamic ? b3_dynamicBody : eb.kinematic ? b3_kinematicBody : b3_staticBody;
    bd.position = {world[0][3], world[1][3], world[2][3]};
    if (body) {
        bd.linearDamping = std::max(body->linearDamping, 0.0f);
        bd.angularDamping = std::max(body->angularDamping, 0.0f);
        bd.gravityScale = body->gravityScale;
    }
    const uint32_t index = reuse >= 0 ? uint32_t(reuse) : uint32_t(entityBodies_.size());
    bd.userData = reinterpret_cast<void*>(kEntityBodyTag | uintptr_t(index));
    eb.id = b3CreateBody(world_, &bd);
    // Its shape, in the entity's space: scaled with it (its Collider's, or the shapes scripts gave it).
    bool shaped = false;
    b3ShapeDef sd = b3DefaultShapeDef();
    sd.density = 1.0f;  // (the body's mass is set below)
    sd.baseMaterial.friction = std::max(collider.friction, 0.0f);
    sd.baseMaterial.restitution = std::clamp(collider.bounciness, 0.0f, 1.0f);
    sd.userData = ownerData(ContactOwner::Entity, e.id());
    sd.enableHitEvents = bd.type != b3_staticBody;  // (sounds: what moves reports)
    sd.filter = layerFilter(collider.layer, collider.ignore);
    sd.isSensor = (collider.flags & 1u) != 0;  // a trigger: reports, collides with nothing
    sd.enableSensorEvents = true;              // (triggers see it)
    if (const auto ss = scriptShapes_.find(e.id()); ss != scriptShapes_.end()) {
        shaped = addScriptShapes(eb.id, sd, ss->second, s, eb.half, eb.offset);
    } else if (e.has<Collider>()) {
        const float as[3] = {std::fabs(s[0]), std::fabs(s[1]), std::fabs(s[2])};
        const b3Vec3 center = {collider.center[0] * s[0], collider.center[1] * s[1], collider.center[2] * s[2]};
        const MeshInstance* mi = e.try_get<MeshInstance>();
        const uint32_t mesh = mi ? pak_->instances()[mi->gpuSlot].mesh : ~0u;
        const b3MeshData* triangles = collider.shape == 2 && mi ? pak_->staticCollider(mesh) : nullptr;
        if (collider.shape == 2 && mi && pak_->liveSlots().ownsMesh(mesh)) {  // (rebuilt when it changes)
            eb.liveMesh = mesh;
            eb.liveRevision = pak_->liveRevision(mesh);
        }
        const uint32_t* builtins = pak_->header().builtinMeshes;
        uint32_t shape = collider.shape;
        float size[3] = {collider.size[0], collider.size[1], collider.size[2]}, offset[3] = {center.x, center.y, center.z};
        // A mesh without a triangle collider, or on a moving body (Box3D moves no triangle meshes,
        // and its hull builder asserts on some meshes): its bounds (the built-in sphere: a ball).
        if (shape == 2 && (!triangles || bd.type != b3_staticBody)) {
            uint32_t meshCount = 0;
            const fpak::MeshGpu* meshes = pak_->view<fpak::MeshGpu>(fpak::Section::Meshes, &meshCount);
            shape = mi && mesh == builtins[uint32_t(fpak::Builtin::Sphere)] ? 1u : 0u;
            for (int a = 0; a < 3; ++a) {
                const float half = mesh < meshCount ? meshes[mesh].posScale[a] * 65535.0f * 0.5f : 0.5f;
                size[a] = shape == 1 ? half : half * 2.0f;
                offset[a] = (mesh < meshCount ? meshes[mesh].posOffset[a] + half : 0.0f) * s[a];
            }
        }
        if (shape == 2) {
            b3CreateMeshShape(eb.id, &sd, triangles, {s[0], s[1], s[2]});
            shaped = true;
        } else if (shape == 3) {  // a capsule along Y: size[0] its radius, size[1] its height
            const float radius = std::max(size[0], 1e-3f) * std::max(as[0], as[2]);
            const float half = std::max(0.5f * size[1] * as[1] - radius, 0.0f);
            const b3Capsule capsule = {{offset[0], offset[1] - half, offset[2]}, {offset[0], offset[1] + half, offset[2]}, radius};
            b3CreateCapsuleShape(eb.id, &sd, &capsule);
            shaped = true;
            eb.half = {radius, half + radius, radius};
        } else if (shape == 1) {
            const b3Sphere ball = {{offset[0], offset[1], offset[2]}, std::max(size[0], 1e-3f) * std::max({as[0], as[1], as[2]})};
            b3CreateSphereShape(eb.id, &sd, &ball);
            shaped = true;
            eb.sphere = true;
            eb.half = {ball.radius, ball.radius, ball.radius};
        } else {
            const b3BoxHull box = b3MakeOffsetBoxHull(std::max(0.5f * size[0] * as[0], 1e-3f), std::max(0.5f * size[1] * as[1], 1e-3f),
                                                      std::max(0.5f * size[2] * as[2], 1e-3f), {offset[0], offset[1], offset[2]});
            b3CreateHullShape(eb.id, &sd, &box.base);
            shaped = true;
            eb.half = {std::max(0.5f * size[0] * as[0], 1e-3f), std::max(0.5f * size[1] * as[1], 1e-3f), std::max(0.5f * size[2] * as[2], 1e-3f)};
        }
        eb.offset = {offset[0], offset[1], offset[2]};
        eb.floats = eb.dynamic && (shape == 0 || shape == 1) && !sd.isSensor;  // (water lifts its box or ball)
    }
    if (eb.dynamic) {  // its mass, as set (the shape's distribution kept; none: a 1 m cube's)
        const float mass = std::max(body->mass, 1e-4f);
        b3MassData md = b3Body_GetMassData(eb.id);
        if (!shaped || md.mass <= 0.0f) {
            md = {};
            md.mass = 1.0f;
            md.inertia = {{1.0f / 6.0f, 0, 0}, {0, 1.0f / 6.0f, 0}, {0, 0, 1.0f / 6.0f}};
        }
        const float k = mass / md.mass;
        md.mass = mass;
        md.inertia.cx = b3MulSV(k, md.inertia.cx);
        md.inertia.cy = b3MulSV(k, md.inertia.cy);
        md.inertia.cz = b3MulSV(k, md.inertia.cz);
        b3Body_SetMassData(eb.id, md);
    }
    eb.prev = eb.curr = eb.written = b3Body_GetTransform(eb.id);
    // A cooked instance's own static collider steps aside (this one stands for it).
    if (const MeshInstance* mi = e.try_get<MeshInstance>())
        if (const auto it = cookedStatic_.find(mi->gpuSlot); it != cookedStatic_.end() && b3Body_IsEnabled(it->second)) {
            b3Body_Disable(it->second);
            setAside_.push_back(it->second);
        }
    if (body) {  // the scripts' body API finds it through the entity
        PhysicsBody b = *body;
        static_assert(sizeof(b3BodyId) == sizeof(b.bodyId));
        std::memcpy(b.bodyId, &eb.id, sizeof(eb.id));
        writingBodyId_ = true;
        e.set<PhysicsBody>(b);
        writingBodyId_ = false;
    }
    entityBodyOf_[e.id()] = index;
    if (reuse >= 0)
        entityBodies_[index] = eb;
    else
        entityBodies_.push_back(eb);
}

void PhysicsWorld::buildEntityBodies()
{
    settle();
    FX_ZONE_CAT("PhysicsWorld::buildEntityBodies", Physics);
    if (!valid())
        return;
    clearEntityBodies();
    entityBodiesBuilt_ = true;
    scene_->propagate();  // (children's world transforms as they are now)
    // In entity order: the same bodies in the same order every run.
    std::vector<flecs::entity_t> ids;
    scene_->world().each([&](flecs::entity e, const PhysicsBody&) { ids.push_back(e.id()); });
    scene_->world().each([&](flecs::entity e, const Collider&) {
        if (!e.has<PhysicsBody>())
            ids.push_back(e.id());
    });
    std::sort(ids.begin(), ids.end());
    for (const flecs::entity_t id : ids) {
        const flecs::entity e(scene_->world(), id);
        const Collider* c = e.try_get<Collider>();
        addEntityBody(e, e.try_get<PhysicsBody>(), c ? *c : Collider{});
    }
    if (!entityBodies_.empty())
        FX_INFO("physics: %zu bodies of the scene's entities (%zu cooked colliders set aside)", entityBodies_.size(), setAside_.size());
}

void PhysicsWorld::addEntityBodies(const std::vector<flecs::entity>& entities)
{
    if (!valid() || !entityBodiesBuilt_)
        return;
    for (const flecs::entity e : entities) {
        if (!e.is_alive() || (!e.has<PhysicsBody>() && !e.has<Collider>()))
            continue;
        const Collider* c = e.try_get<Collider>();
        addEntityBody(e, e.try_get<PhysicsBody>(), c ? *c : Collider{});
    }
}

void PhysicsWorld::clearEntityBodies()
{
    settle();
    entityBodiesBuilt_ = false;
    ++motionsRevision_;
    motions_.clear();  // (the game stopped: nothing slides or rolls any more)
    movingBlocks_.clear();
    impacts_.clear();
    results_.impacts.clear();  // (a background step's, not given out yet; the spawned bodies' poses still are)
    results_.triggers.clear();
    results_.motions.clear();
    waterEntries_.clear();
    waterStirs_.clear();
    wetStep_.clear();
    for (EntityBody& eb : entityBodies_) {
        if (b3Body_IsValid(eb.id))
            b3DestroyBody(eb.id);
        if (eb.entity.is_alive())
            if (const PhysicsBody* b = eb.entity.try_get<PhysicsBody>()) {
                PhysicsBody cleared = *b;
                std::memset(cleared.bodyId, 0, sizeof(cleared.bodyId));
                writingBodyId_ = true;
                eb.entity.set<PhysicsBody>(cleared);
                writingBodyId_ = false;
            }
    }
    moversStale_ = true;
    entityBodies_.clear();
    entityBodyOf_.clear();
    dirtyBodies_.clear();
    scriptShapes_.clear();  // (X4) the game's
    triggers_.clear();
    clearJoints();
    for (const b3BodyId id : setAside_)
        if (b3Body_IsValid(id))
            b3Body_Enable(id);
    setAside_.clear();
}

// The entity bodies that move, in their order: in a city of 21,000 parts that stand, to look at each took 0.8 ms a step.
const std::vector<uint32_t>& PhysicsWorld::movers()
{
    if (moversStale_) {
        moversStale_ = false;
        movers_.clear();
        for (uint32_t i = 0; i < uint32_t(entityBodies_.size()); ++i)
            if (entityBodies_[i].dynamic || entityBodies_[i].kinematic)
                movers_.push_back(i);
    }
    return movers_;
}

void PhysicsWorld::writeEntityBodies(float alpha)
{
    FX_ZONE_CAT("PhysicsWorld::writeEntityBodies", Physics);
    for (const uint32_t k : movers()) {
        EntityBody& eb = entityBodies_[k];
        if (!eb.dynamic || !eb.entity.is_alive())
            continue;
        b3WorldTransform t = eb.curr;
        if (alpha < 1.0f) {
            t.p = b3Lerp(eb.prev.p, eb.curr.p, alpha);
            t.q = b3NLerp(eb.prev.q, eb.curr.q, alpha);
        }
        if (std::memcmp(&t, &eb.written, sizeof(t)) == 0)
            continue;  // at rest (or paused): the entity keeps its transform
        eb.written = t;
        const b3Matrix3 m = b3MakeMatrixFromQuat(t.q);
        const float3 cols[3] = {f3(m.cx) * eb.scale.x, f3(m.cy) * eb.scale.y, f3(m.cz) * eb.scale.z};
        float world[3][4];
        for (int row = 0; row < 3; ++row) {
            world[row][0] = (&cols[0].x)[row];
            world[row][1] = (&cols[1].x)[row];
            world[row][2] = (&cols[2].x)[row];
        }
        world[0][3] = float(t.p.x);
        world[1][3] = float(t.p.y);
        world[2][3] = float(t.p.z);
        scene_->setWorld(eb.entity, world);  // (a child's LocalTransform follows)
    }
}

void PhysicsWorld::shutdown()
{
    stepThread_.reset();  // (its step done)
    gpuMaking_.reset();
    gpuLater_ = -1;
    pending_ = false;
    results_ = {};
    counts_ = {};
    waking_.clear();
    wakingNow_.clear();
    blasts_.clear();
    kicksNow_.clear();
    dropKept();
    kept_.clear();
    stepHashes_.clear();
    for (TerrainTile& t : terrainTiles_)
        dropTerrainTile(t);
    terrainTiles_.clear();
    terrain_ = nullptr;
    scatterCells_.clear();  // (destroyed with the world)
    scatterBodies_.clear();
    scatterFree_.clear();
    moversStale_ = true;
    entityBodies_.clear();  // (destroyed with the world)
    entityBodyOf_.clear();
    dirtyBodies_.clear();
    joints_.clear();
    if (bodyObserver_)
        bodyObserver_.destruct();
    if (colliderObserver_)
        colliderObserver_.destruct();
    setAside_.clear();
    cookedStatic_.clear();
    if (b3World_IsValid(world_))
        b3DestroyWorld(world_);
    world_ = {};
    bodies_.clear();
    liveBodies_ = 0;
    active_.clear();
    posedBodies_.clear();
    posedStep_.items.clear();
    posedStep_.results = nullptr;
    ++posedStep_.revision;
    left_.clear();
    staticBodies_.clear();
    lockedBodies_.clear();
}

uint64_t PhysicsWorld::spawn(Shape shape, float3 position, float3 size, float3 velocity, float3 angularVelocity,
                             uint32_t tint)
{
    settle();
    Pool& pool = pools_[shape == Shape::Box ? 0 : 1];
    const uint32_t local = pool.next;
    pool.next = (pool.next + 1) % pool.capacity;

    // Recycle the slot's previous body (oldest first): its instance is overwritten below.
    uint32_t index;
    if (pool.bodyOfSlot[local] >= 0) {
        index = uint32_t(pool.bodyOfSlot[local]);
        Body& old = bodies_[index];
        unpose(old);
        if (old.live) {
            old.live = false;
            --liveBodies_;
            b3DestroyBody(old.id);
            if (old.entity.is_alive())
                old.entity.destruct();
        }
    } else {
        index = uint32_t(bodies_.size());
        bodies_.emplace_back();
    }
    pool.bodyOfSlot[local] = int32_t(index);

    Body& b = bodies_[index];
    if (b.active)  // still in the active list: it keeps its entry
        b.active = false, active_.erase(std::find(active_.begin(), active_.end(), index));
    b = Body{};
    b.slot = pool.firstSlot + local;
    b.shape = shape;
    b.tint = tint;
    b.live = true;
    ++liveBodies_;
    b.serial = spawnCount_++;

    b3BodyDef bd = b3DefaultBodyDef();
    bd.type = b3_dynamicBody;
    bd.position = v3(position);
    bd.linearVelocity = v3(velocity);
    bd.angularVelocity = v3(angularVelocity);
    bd.userData = reinterpret_cast<void*>(uintptr_t(index));
    bd.angularDamping = kPieceDamping;
    b.id = b3CreateBody(world_, &bd);
    const b3ShapeDef sd = pieceShape();
    b3ShapeId shapeId;
    if (shape == Shape::Box) {
        const b3BoxHull box = b3MakeBoxHull(size.x, size.y, size.z);
        shapeId = b3CreateHullShape(b.id, &sd, &box.base);
        b.scale = size * 2.0f;
        b.half = size;
    } else {
        const b3Sphere sphere = {{0.0f, 0.0f, 0.0f}, size.x};
        shapeId = b3CreateSphereShape(b.id, &sd, &sphere);
        b.scale = {size.x * 2.0f, size.x * 2.0f, size.x * 2.0f};
        b.half = {size.x, size.x, size.x};
    }
    b.prev = b.curr = b3Body_GetTransform(b.id);
    b.touched = launch_ + 1;  // (lastMotion: no step moved it yet, and it may be thrown)

    WorldTransform wt = {};
    const fpak::InstanceGpu r = row(b, b.curr);
    std::memcpy(wt.rows, r.world, sizeof(wt.rows));
    // ECS mirror (transform updated per physics step); RigidBody.bodyId holds the b3BodyId bits.
    RigidBody rb = {};
    static_assert(sizeof(b3BodyId) == sizeof(rb.bodyId));
    std::memcpy(rb.bodyId, &b.id, sizeof(b.id));
    rb.index = index;
    b.entity = scene_->world().entity().set<WorldTransform>(wt).set<MeshInstance>({pool.mesh, b.slot}).set<RigidBody>(rb);
    b3Shape_SetUserData(shapeId, ownerData(ContactOwner::Entity, b.entity.id()));
    posedDirty_ = true;
    activate(index);
    return b.entity.id();
}

uint32_t PhysicsWorld::nextOfPool(Pool& pool)
{
    const uint32_t local = pool.next;
    pool.next = (pool.next + 1) % pool.capacity;
    if (pool.bodyOfSlot[local] < 0) {
        pool.bodyOfSlot[local] = int32_t(bodies_.size());
        bodies_.emplace_back();
        bodies_.back().slot = pool.firstSlot + local;
    }
    return uint32_t(pool.bodyOfSlot[local]);
}

uint32_t PhysicsWorld::reservePieces(uint32_t count, std::vector<uint64_t>& made)
{
    settle();
    Pool& pool = pools_[0];
    const uint32_t first = pool.next, n = std::min(count, pool.capacity);
    WorldTransform wt = {};
    wt.rows[0] = wt.rows[5] = wt.rows[10] = 1.0f;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t index = nextOfPool(pool);
        Body& b = bodies_[index];
        if (b.live || b.entity.is_alive())
            continue;
        RigidBody rb = {};
        rb.index = index;
        b.entity = scene_->world().entity().set<WorldTransform>(wt).set<MeshInstance>({pool.mesh, b.slot}).set<RigidBody>(rb);
        made.push_back(b.entity.id());
    }
    pool.next = first;
    return n;
}

void PhysicsWorld::spawnPieces(const Piece* pieces, uint32_t count, uint64_t* entities)
{
    FX_ZONE_CAT("PhysicsWorld::spawnPieces", Physics);
    Pool& pool = pools_[0];
    const std::vector<fpak::MeshGpu>& meshes = pak_->meshes();
    count = std::min(count, pool.capacity);
    waking_.reserve(waking_.size() + count);
    for (uint32_t i = 0; i < count; ++i) {
        const Piece& p = pieces[i];
        const uint32_t index = nextOfPool(pool);
        Body& b = bodies_[index];
        unpose(b);
        Waking w = {index, b3_nullBodyId};
        if (b.live) {
            if (Waking* const before = wakingOf(index)) {  // (made or enabled since the last step)
                before->index = kNoBody;
                w.id = before->piece ? b3_nullBodyId : b.id;
            } else {
                w.id = b.id;
            }
        }
        // (An instance's room in the renderer is that of its pool's mesh: one chunk.)
        const bool own = p.mesh < meshes.size() && meshes[p.mesh].clusterCount <= 64;
        const flecs::entity entity = b.entity;
        const uint32_t slot = b.slot;
        liveBodies_ += b.live ? 0 : 1;
        const bool active = b.active;
        b = Body{};
        b.slot = slot;
        b.active = active;
        b.live = true;
        b.serial = spawnCount_++;
        b.half = {p.half[0], p.half[1], p.half[2]};
        b.mesh = own ? p.mesh : ~0u;
        b.material = p.material;
        b.scale = own ? float3{1.0f, 1.0f, 1.0f} : b.half * 2.0f;
        b.tint = p.tint;
        b.placed = launch_;
        w.piece = true;
        w.serial = b.serial;
        w.at.p = {p.position[0], p.position[1], p.position[2]};
        w.at.q = {{p.rotation[0], p.rotation[1], p.rotation[2]}, p.rotation[3]};
        w.half = {std::max(p.half[0], 0.01f), std::max(p.half[1], 0.01f), std::max(p.half[2], 0.01f)};
        w.v = {p.velocity[0], p.velocity[1], p.velocity[2]};
        w.w = {p.angular[0], p.angular[1], p.angular[2]};
        b.prev = b.curr = w.at;

        WorldTransform wt = {};
        const fpak::InstanceGpu r = row(b, b.curr);
        std::memcpy(wt.rows, r.world, sizeof(wt.rows));
        if (entity.is_alive()) {
            b.entity = entity;
            b.entity.set<WorldTransform>(wt).set<MeshInstance>({r.mesh, slot});
            if (!b.entity.enabled())
                b.entity.enable();
        } else {
            RigidBody rb = {};
            rb.index = index;
            b.entity = scene_->world().entity().set<WorldTransform>(wt).set<MeshInstance>({r.mesh, slot}).set<RigidBody>(rb);
        }
        w.entity = b.entity.id();
        b.waking = uint32_t(waking_.size());
        waking_.push_back(w);
        posedDirty_ = true;
        activate(index);
        if (entities)
            entities[i] = b.entity.id();
    }
}

void PhysicsWorld::blast(float3 center, float radius, float speed)
{
    blasts_.push_back({center, radius, speed});
}

void PhysicsWorld::removeSpawnedSince(uint64_t count)
{
    settle();
    for (uint32_t index = 0; index < bodies_.size(); ++index) {
        Body& b = bodies_[index];
        if (!b.live || b.serial < count)
            continue;
        unpose(b);
        b3DestroyBody(b.id);
        if (b.entity.is_alive())
            b.entity.destruct();
        b.live = false;
        --liveBodies_;
        removed_.push_back(index);
    }
}

int32_t PhysicsWorld::poolBodyOf(uint64_t entity) const
{
    const flecs::world& world = scene_->world();
    if (!entity || !world.is_alive(entity))
        return -1;
    const RigidBody* rb = flecs::entity(world, entity).try_get<RigidBody>();
    if (!rb || rb->index >= bodies_.size() || !bodies_[rb->index].live || bodies_[rb->index].entity.id() != entity)
        return -1;
    return int32_t(rb->index);
}

bool PhysicsWorld::removeBody(uint64_t entity)
{
    settle();
    const int32_t index = poolBodyOf(entity);
    if (index < 0) {
        // An entity's own body (its PhysicsBody or Collider) goes now, not at the next step: a query
        // before then would hit it and name an entity that is gone.
        const auto it = entityBodyOf_.find(entity);
        if (it == entityBodyOf_.end())
            return false;
        EntityBody& eb = entityBodies_[it->second];
        if (b3Body_IsValid(eb.id))
            b3DestroyBody(eb.id);  // (its joints with it)
        eb.id = b3_nullBodyId;
        eb.dynamic = eb.kinematic = eb.floats = false;
        return true;
    }
    Body& b = bodies_[uint32_t(index)];
    unpose(b);
    b.live = false;
    --liveBodies_;
    b3DestroyBody(b.id);
    posedDirty_ = true;
    removed_.push_back(uint32_t(index));
    return true;
}

bool PhysicsWorld::setBodyEnabled(uint64_t entity, bool enabled)
{
    const int32_t index = poolBodyOf(entity);
    if (index < 0) {
        if (const auto it = entityBodyOf_.find(entity); it != entityBodyOf_.end())
            toggled_.push_back(it->second);
        return false;
    }
    Body& b = bodies_[uint32_t(index)];
    if (b.hidden == !enabled)
        return true;
    Waking* const w = wakingOf(uint32_t(index));
    if (stepThread_ && stepThread_->ready.load() > 0 && kept_.empty() && !(w && w->piece)) {
        // Thousands may be at once (a building's pieces), some 2 us each: the next step's thread does it.
        if (w) {
            w->off = !enabled;
            w->linear = w->angular = false;
        } else {
            b.waking = uint32_t(waking_.size());
            waking_.push_back({uint32_t(index), b.id});
            waking_.back().off = !enabled;
        }
    } else {
        settle();
        if (enabled)
            b3Body_Enable(b.id);
        else
            b3Body_Disable(b.id);
        b.touched = launch_ + 1;
    }
    unpose(b);
    b.hidden = !enabled;
    b.fresh = true;  // (streamed once more: hidden, or shown again)
    posedDirty_ = true;
    activate(uint32_t(index));
    return true;
}

bool PhysicsWorld::throwWaking(uint64_t entity, const float* linear, const float* angular)
{
    if (waking_.empty())
        return false;
    const int32_t index = poolBodyOf(entity);
    Waking* const w = index < 0 ? nullptr : wakingOf(uint32_t(index));
    if (!w || w->off)
        return false;
    if (linear)
        w->linear = true, w->v = {linear[0], linear[1], linear[2]};
    if (angular)
        w->angular = true, w->w = {angular[0], angular[1], angular[2]};
    return true;
}

void PhysicsWorld::dropPile(float3 center, uint32_t count, uint32_t seed, uint32_t layers)
{
    const uint32_t side = std::max(1u, uint32_t(std::ceil(std::sqrt(float(count) / float(std::max(layers, 1u))))));
    const float spacing = 0.8f;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t layer = i / (side * side), cell = i % (side * side);
        const float3 p = {center.x + (float(cell % side) - 0.5f * float(side - 1)) * spacing,
                          center.y + float(layer) * spacing,
                          center.z + (float(cell / side) - 0.5f * float(side - 1)) * spacing};
        const uint32_t k = seed * 7919u + i;
        const float3 jitter = {(unit(k * 3 + 0) - 0.5f) * 0.1f, 0.0f, (unit(k * 3 + 1) - 0.5f) * 0.1f};
        const float3 spin = {unit(k * 5 + 2) - 0.5f, unit(k * 5 + 3) - 0.5f, unit(k * 5 + 4) - 0.5f};
        const float s = 0.18f + 0.14f * unit(k * 7 + 5);
        if (hash(k) & 1)
            spawn(Shape::Box, p + jitter, {s, s * (0.7f + 0.6f * unit(k * 11)), s}, {0, 0, 0}, spin * 2.0f,
                  paletteTint(hash(k + 1)));
        else
            spawn(Shape::Sphere, p + jitter, {s * 1.1f, 0, 0}, {0, 0, 0}, spin, paletteTint(hash(k + 1)));
    }
}

void PhysicsWorld::fire(float3 origin, float3 direction)
{
    static uint32_t shots = 0;
    ++shots;
    spawn(Shape::Sphere, origin + direction * 0.8f, {0.25f, 0, 0}, direction * 25.0f, {0, 0, 0}, paletteTint(shots));
}

void PhysicsWorld::unpose(Body& b)
{
    if (!b.posed)
        return;
    left_.push_back({b.slot, row(b, b.curr)});
    if (b.posed <= posedStep_.items.size() && posedStep_.items[b.posed - 1].slot == b.slot) {
        posedStep_.items[b.posed - 1].slot = PosedStep::kNoSlot;
        posedStep_.changed.push_back(b.posed - 1);
        ++posedStep_.revision;
    }
    b.posed = 0;
    posedDirty_ = true;
}

void PhysicsWorld::activate(uint32_t index)
{
    if (!bodies_[index].active) {
        bodies_[index].active = true;
        active_.push_back(index);
    }
}

// Buoyancy: each body split into cells (boxes: 2^3, 3^3 when longer than 2 m; spheres: their
// submerged cap), each pushed up by the water it displaces where it is, at its own centre (so a
// tilted box rights itself and floats at its density's depth). Drag on each cell's velocity
// relative to the flow (quadratic, plus a little linear so bodies settle), never more than
// stops it in one step. Bodies in moving water stay awake. In body order: deterministic.
static b3Pos toPos(float3 p)
{
    b3Pos r;  // (float or double, as Box3D is built)
    r.x = p.x;
    r.y = p.y;
    r.z = p.z;
    return r;
}

void PhysicsWorld::applyWater()
{
    FX_ZONE_CAT("PhysicsWorld::applyWater", Physics);
    waterStirs_.clear();
    waterTop_ = water_->top();
    // (Its pose is at hand here: asking Box3D for 78,000 took 12 ms. Pieces spawned since the last step have no body
    // yet. Most of what is low enough isn't in any water: that is found out by several threads.)
    constexpr uint32_t kBlock = 1024;
    constexpr uint64_t kDrySteps = 8;
    const bool lowOnly = std::exchange(lowKnown_, false) && stepIndex_ % kDrySteps != 0;
    std::vector<std::vector<uint32_t>> wet(lowOnly ? low_.size() : (bodies_.size() + kBlock - 1) / kBlock);
    forEach(uint32_t(wet.size()), 1, [&](uint32_t block) {
        const uint32_t first = lowOnly ? 0 : block * kBlock;
        const uint32_t end = lowOnly ? uint32_t(low_[block].size()) : uint32_t(std::min(size_t(block + 1) * kBlock, bodies_.size()));
        for (uint32_t k = first; k < end; ++k) {
            const uint32_t i = lowOnly ? low_[block][k] : k;
            if (i >= bodies_.size())
                continue;
            const Body& b = bodies_[i];
            if (!b.live || b.id.index1 == 0 || float(b.curr.p.y) - length(b.half) > waterTop_)
                continue;
            const float3 p = {float(b.curr.p.x), float(b.curr.p.y), float(b.curr.p.z)};
            if (water_->mayTouch(p, 2.0f * std::max(b.half.x, std::max(b.half.y, b.half.z))))
                wet[block].push_back(i);
        }
    });
    struct Floating {
        b3BodyId id;
        bool sphere;
        float3 half, offset;
    };
    std::vector<Floating> floating;
    for (const std::vector<uint32_t>& some : wet)
        for (const uint32_t i : some)
            if (b3Body_IsEnabled(bodies_[i].id))  // (not one that this step's thread enables)
                floating.push_back({bodies_[i].id, bodies_[i].shape == Shape::Sphere, bodies_[i].half, {0.0f, 0.0f, 0.0f}});
    for (const EntityBody& eb : entityBodies_)
        if (eb.floats && b3Body_IsEnabled(eb.id))
            floating.push_back({eb.id, eb.sphere, eb.half, eb.offset});
#if defined(BOX3D_GPU)
    // Pre-stage both GPU pose slots once on the main thread so worker threads read latestResult lock-free.
    if (!floating.empty() && gpuMade_ && b3World_HasGpuPoses(world_))
        (void)b3World_GetGpuPoses(world_);
#endif
    // What the water does to each, by several threads (the height of the sea at a point is a sum of many waves);
    // then it is done to them, one after the other.
    std::vector<WaterPush> pushes(floating.size());
    forEach(uint32_t(floating.size()), 1, [&](uint32_t i) {
        const Floating& f = floating[i];
        pushes[i] = floatBody(f.id, f.sphere, f.half, f.offset);
    });
    for (size_t i = 0; i < pushes.size(); ++i) {
        const b3BodyId id = floating[i].id;
        const WaterPush& w = pushes[i];
        if (w.wakes)
            b3Body_SetAwake(id, true);
        if (w.pushed)
            b3Body_ApplyForceToCenter(id, w.force, false);
        if (w.hasTorque)
            b3Body_ApplyTorque(id, w.torque, false);
        if (!w.wet)
            continue;
        // Sounds: falling in (in the water this step and not the last, moving down), and stirring it while at the
        // surface.
        const uint64_t key = bodyKey(id);
        const auto it = wetStep_.find(key);
        if ((it == wetStep_.end() || it->second + 1 < stepIndex_) && w.entry.speed > 0.5f)
            waterEntries_.push_back(w.entry);
        wetStep_[key] = stepIndex_;
        if (w.stirs)
            waterStirs_.push_back(w.stir);
        if (w.splash > 0.0f)
            water_->splash(w.stir.point.x, w.stir.point.z, w.splashRadius, w.splash);
    }
}

PhysicsWorld::WaterPush PhysicsWorld::floatBody(b3BodyId id, bool sphere, float3 half, float3 offset) const
{
    WaterPush push;
    constexpr float kG = 9.81f;
#if defined(BOX3D_GPU)
    b3GpuBodyMotion bm;
    if (!b3World_GetBodyMotion(world_, id, &bm))
        return push;
#else
    struct {
        b3WorldTransform transform;
        b3Pos center;
        b3Vec3 linearVelocity;
        b3Vec3 angularVelocity;
        float mass;
        float gravityScale;
        bool awake;
    } bm;
    bm.transform = b3Body_GetTransform(id);
    const b3MassData md = b3Body_GetMassData(id);
    bm.center = b3TransformWorldPoint(bm.transform, md.center);
    bm.linearVelocity = b3Body_GetLinearVelocity(id);
    bm.angularVelocity = b3Body_GetAngularVelocity(id);
    bm.mass = md.mass;
    bm.gravityScale = b3Body_GetGravityScale(id);
    bm.awake = b3Body_IsAwake(id);
#endif
    const b3WorldTransform t = bm.transform;
    const b3Vec3 o0 = b3RotateVector(t.q, {offset.x, offset.y, offset.z});
    const float3 c = {float(t.p.x) + o0.x, float(t.p.y) + o0.y, float(t.p.z) + o0.z};  // the shape's centre
    const float reach = 2.0f * std::max(half.x, std::max(half.y, half.z));  // (full extent)
    if (c.y - length(half) > waterTop_)
        return push;  // (above any wave: most of what lies about in a scene that has the sea beside it)
    const int32_t bodyIdx = water_->findBodyAt(c.x, c.z);
    if (bodyIdx < 0)
        return push;
    const WaterSystem::Body& wb = *water_->body(uint32_t(bodyIdx));
    if (!wb.desc.buoyancy)
        return push;
    float minY = 0.0f, maxY = 0.0f;
    water_->heightRange(wb, minY, maxY);
    if (c.y - reach > maxY)
        return push;  // well above this body's highest wave
    const bool isRiver = wb.desc.shape == WaterShape::River;
    const bool multiNonOcean = water_->count() > 1 && wb.desc.shape != WaterShape::Ocean;
    bool haveCentreHeight = false;
    float centreHeight = 0.0f;
    float3 centreFlow = {wb.flowX, 0.0f, wb.flowZ};
    if (isRiver) {
        const WaterSample cs = water_->sample(c);
        if (cs.body < 0 || cs.depth < -reach)
            return push;
        centreHeight = cs.height;
        centreFlow = cs.flow;
        haveCentreHeight = true;
    } else if (c.y - reach > minY) {
        centreHeight = water_->sampleHeight(wb, c.x, c.z);
        haveCentreHeight = true;
        if (centreHeight - c.y < -reach)
            return push;  // not in water (or well above it)
    }
    const WaterMaterial& m = wb.material;
    const float mass = bm.mass;
    const bool moving = wb.waveCount > 0 || m.flowSpeed != 0.0f;
    if (moving && !bm.awake)
        push.wakes = true;
    auto pointVel = [&](float3 p) {
        return b3Add(bm.linearVelocity, b3Cross(bm.angularVelocity, b3SubPos(toPos(p), bm.center)));
    };
    // The lift at points (the ball's centre, or each cell's), and how stiff it is: newtons per
    // metre the body sinks at the waterline. Each point's depth is taken where it will be at the
    // step's end: a spring pushing from where the body was adds energy at every bounce (a step
    // is long next to a light body's bob), one from where it is going takes it out.
    auto ahead = [&](float3 p) {
        const b3Vec3 v = pointVel(p);
        return float3{p.x + v.x * kStep, p.y + v.y * kStep, p.z + v.z * kStep};
    };
    float3 at[27];
    float up[27], shares[27];
    uint32_t count = 0;
    float volume = 0.0f, stiffness = 0.0f, waterline = 0.0f;  // (waterline: the area cut by the surface, m^2)
    if (sphere) {
        const float r = half.x;
        const float3 q = ahead(c);
        float sHeight = 0.0f;
        if (q.y - r >= maxY) {
            return push;
        } else if (q.y + r <= minY && (wb.desc.shape == WaterShape::Ocean || water_->inside(wb, q.x, q.z))) {
            sHeight = minY;
        } else if (multiNonOcean) {
            const WaterSample s = water_->sample(q);
            if (s.body < 0)
                return push;
            sHeight = s.height;
        } else {
            sHeight = water_->sampleHeight(wb, q.x, q.z);
        }
        const float h = std::clamp(sHeight - (q.y - r), 0.0f, 2.0f * r);
        const float submerged = kPi * h * h * (3.0f * r - h) / 3.0f;
        volume = 4.0f / 3.0f * kPi * r * r * r;
        if (submerged <= 0.0f)
            return push;
        at[0] = c;
        up[0] = m.density * kG * submerged;
        shares[0] = submerged / volume;
        count = 1;
        stiffness = m.density * kG * kPi * r * r;
        waterline = h < 2.0f * r ? kPi * h * (2.0f * r - h) : 0.0f;
    } else {
        const uint32_t n = reach > 2.0f ? 3u : 2u;
        volume = 8.0f * half.x * half.y * half.z / float(n * n * n);  // (a cell's)
        // The cell's vertical half extent in the world (its box turned by the body).
        const b3Vec3 ax = b3RotateVector(t.q, {half.x / float(n), 0.0f, 0.0f});
        const b3Vec3 ay = b3RotateVector(t.q, {0.0f, half.y / float(n), 0.0f});
        const b3Vec3 az = b3RotateVector(t.q, {0.0f, 0.0f, half.z / float(n)});
        const float cellHalfY = std::max(std::fabs(ax.y) + std::fabs(ay.y) + std::fabs(az.y), 1e-3f);
        for (uint32_t i = 0; i < n * n * n; ++i) {
            const float3 local = {half.x * ((float(i % n) + 0.5f) * 2.0f / float(n) - 1.0f),
                                  half.y * ((float((i / n) % n) + 0.5f) * 2.0f / float(n) - 1.0f),
                                  half.z * ((float(i / (n * n)) + 0.5f) * 2.0f / float(n) - 1.0f)};
            const b3Vec3 o = b3RotateVector(t.q, {local.x, local.y, local.z});
            const float3 p = {c.x + o.x, c.y + o.y, c.z + o.z};
            const float3 q = ahead(p);
            if (q.y - cellHalfY >= maxY)
                continue;
            float share;
            if (q.y + cellHalfY <= minY && (wb.desc.shape == WaterShape::Ocean || water_->inside(wb, q.x, q.z))) {
                share = 1.0f;
            } else {
                float sHeight;
                if (multiNonOcean) {
                    const WaterSample s = water_->sample(q);
                    if (s.body < 0)
                        continue;
                    sHeight = s.height;
                } else {
                    sHeight = water_->sampleHeight(wb, q.x, q.z);
                }
                share = std::clamp((sHeight - (q.y - cellHalfY)) / (2.0f * cellHalfY), 0.0f, 1.0f);
                if (share <= 0.0f)
                    continue;
            }
            if (share < 1.0f)
                waterline += volume / (2.0f * cellHalfY);
            at[count] = p;
            up[count] = m.density * kG * volume * share;
            shares[count++] = share / float(n * n * n);
        }
        if (count == 0)
            return push;
        stiffness = m.density * kG * volume * float(n * n) / (2.0f * cellHalfY);  // (one cell per column)
    }
    // Added mass: what the body pushes also moves the water around it (half its displaced volume
    // for a ball), so it answers the water as if that much heavier: a light body plunges by how
    // fast it came in, comes back up and bobs instead of being stopped dead. Never lighter than
    // a step resolves (a beach ball, lifted by thousands of times its weight, would ring). The
    // water's push (lift, drag, damping) is scaled to the body's own share of that mass, about
    // its weight: the depth it floats at is kept.
    float lift = 0.0f;
    for (uint32_t i = 0; i < count; ++i)
        lift += up[i];
    const float added = 0.5f * lift / kG;
    const float inertia = std::max(mass + added, stiffness * kStep * kStep);
    const float own = mass / inertia;
    const float weight = mass * kG * bm.gravityScale;
    const float k = own + (1.0f - own) * std::max(weight, 0.0f) / lift;
    auto addForceAt = [&](float3 p, b3Vec3 f) {
        push.force = b3Add(push.force, f);
        push.torque = b3Add(push.torque, b3Cross(b3SubPos(toPos(p), bm.center), f));
        push.pushed = true;
        push.hasTorque = true;
    };
    for (uint32_t i = 0; i < count; ++i) {
        addForceAt(at[i], {0.0f, up[i] * k, 0.0f});
        const b3Vec3 v = pointVel(at[i]);
        const float3 flow = isRiver ? water_->sample(at[i]).flow : centreFlow;
        const float3 rel = {v.x - flow.x * m.current, v.y, v.z - flow.z * m.current};
        const float speed = length(rel);
        if (speed >= 1e-4f) {
            const float area = std::cbrt(volume * volume);
            float f = m.drag * shares[i] * m.density * (0.5f * area * speed + 2.0f * volume) * speed;
            f = std::min(f, mass * shares[i] * speed / kStep) * own;  // (no reversal in one step)
            const float3 force = rel * (-f / speed);
            addForceAt(at[i], {force.x, force.y, force.z});
        }
    }
    // Heave: moving up or down through the surface makes waves that carry energy off: damped by
    // how much the waterline cuts, at 0.15 of critical (drag 1), so a drop bobs two or three
    // times, each smaller.
    const b3Vec3 v = bm.linearVelocity;
    const float size = sphere ? half.x : std::cbrt(half.x * half.y * half.z);
    if (!haveCentreHeight && (waterline > 0.0f || -v.y > 0.5f)) {
        centreHeight = water_->sampleHeight(wb, c.x, c.z);
        haveCentreHeight = true;
    }
    const float3 surface = {c.x, centreHeight, c.z};
    push.wet = true;
    push.entry = {surface, -v.y, size, mass, bodyIdx};
    push.stirs = waterline > 0.0f;
    const float3 rel = {v.x - centreFlow.x * m.current, v.y, v.z - centreFlow.z * m.current};
    push.stir = {bodyKey(id), surface, length(rel), std::sqrt(waterline / kPi), bodyIdx};
    if (waterline > 0.0f) {
        const float damp = std::min(0.3f * m.drag * std::sqrt(m.density * kG * waterline * inertia), inertia / kStep);
        push.force.y -= v.y * damp * own;
        push.pushed = true;
    }
    // Its wake (ripples): the water it pushes through the surface in a step (waterline area x
    // vertical speed) raised around it, over twice its width (a whole plunge: a few cm to a few
    // tens), plus a little for sliding along the surface. Each bob makes rings again.
    if (m.ripples && waterline > 0.0f) {
        const float radius = 2.0f * std::max(std::sqrt(waterline / kPi), 0.5f * reach);
        const float pushed = waterline * std::min(std::fabs(v.y), 8.0f) * kStep / (kPi * radius * radius);
        const float slide = std::min(std::sqrt(v.x * v.x + v.z * v.z), 8.0f) * 0.004f * reach;
        if (pushed + slide > 2e-4f)
            push.splash = std::min(pushed + slide, 0.05f) * m.rippleStrength, push.splashRadius = radius;
    }
    if (sphere) {
        const b3Vec3 w = bm.angularVelocity;
        const float r = half.x, damp = 0.5f * m.drag * shares[0] * mass * r * r;
        push.torque = b3Add(push.torque, {-w.x * damp, -w.y * damp, -w.z * damp});
        push.hasTorque = true;
    }
    return push;
}

void PhysicsWorld::step()
{
    FX_ZONE_CAT("PhysicsWorld::step", Physics);
    stepBegin();
    stepEnd();
}

void PhysicsWorld::stepBegin()
{
    FX_ZONE_CAT("PhysicsWorld::stepBegin", Physics);
    if (renderPosed_) {  // (the tick sees the simulation's poses, not the render's in-between ones)
        writeEntityBodies(1.0f);
        renderPosed_ = false;
    }
    // Live meshes whose triangles changed: the bodies on them are built again (their new collider).
    if (pak_ && pak_->liveGeneration() != liveGeneration_) {
        liveGeneration_ = pak_->liveGeneration();
        for (const EntityBody& eb : entityBodies_)
            if (eb.liveMesh != ~0u && eb.entity.is_alive() && pak_->liveRevision(eb.liveMesh) != eb.liveRevision)
                dirtyBodies_.push_back(eb.entity.id());
    }
    if (!dirtyBodies_.empty()) {  // (components set or removed since the last step)
        std::vector<flecs::entity_t> dirty;
        dirty.swap(dirtyBodies_);
        std::sort(dirty.begin(), dirty.end());
        dirty.erase(std::unique(dirty.begin(), dirty.end()), dirty.end());
        for (const flecs::entity_t id : dirty)
            rebuild(id);
    }
    for (uint32_t i : active_)
        bodies_[i].prev = bodies_[i].curr;  // bodies without a move event stop interpolating
    // Static bodies are asked about their entities kStaticSlice a step, in turn (a factory's
    // thousands of belts): their entities' removal reaches rebuild() anyway, and being disabled is
    // seen within a few steps. Moving bodies are asked every step.
    constexpr size_t kStaticSlice = 1024;
    const size_t count = entityBodies_.size();
    const size_t sliceFrom = count > kStaticSlice ? staticTurn_ % count : 0;
    const size_t sliceTo = count > kStaticSlice ? sliceFrom + kStaticSlice : count;
    staticTurn_ = count > kStaticSlice ? sliceTo % count : 0;
    const auto ready = [&](size_t k) {
        EntityBody& eb = entityBodies_[k];
        eb.prev = eb.curr;
        // (its entity went: a script's, a spawned prefab's. Its body may be gone already: a collider's
        // removal made it dirty, and rebuild above destroyed it. A dead entity is never asked more.)
        if (!eb.entity.is_alive()) {
            if (b3Body_IsValid(eb.id))
                b3DestroyBody(eb.id);
            eb.id = b3_nullBodyId;
            eb.dynamic = eb.kinematic = eb.floats = false;
            return;
        }
        follow(eb);
        // Kinematic bodies follow their entity (scripts, animation): reaching it over the step.
        if (eb.kinematic && eb.entity.is_alive())
            if (const WorldTransform* t = eb.entity.try_get<WorldTransform>()) {
                b3WorldTransform target;
                float s[3];
                if (!splitWorld(rows3x4(t->rows), target.q, s))
                    return;
                target.p = toPos({t->rows[3], t->rows[7], t->rows[11]});
                b3Body_SetTargetTransform(eb.id, target, kStep, true);
            }
    };
    if (count <= kStaticSlice) {
        for (size_t k = 0; k < count; ++k)
            ready(k);
    } else {
        for (const uint32_t k : movers())
            ready(k);
        for (size_t n = sliceFrom; n < sliceTo; ++n)
            if (const EntityBody& eb = entityBodies_[n % count]; !eb.dynamic && !eb.kinematic)
                ready(n % count);
    }
    if (onStep_)
        onStep_(kStep);  // (scripts' OnFixedUpdate: forces for this step)
    // (Those the scripts disabled go now: what breaks leaves room for its pieces in the same step.)
    for (const uint32_t k : toggled_)
        if (k < entityBodies_.size() && entityBodies_[k].entity.is_alive())
            follow(entityBodies_[k]);
    toggled_.clear();
    holdLocks();
}

// A disabled entity's body stops with it (a script's Enabled; a scene's entity destroyed while the editor plays),
// and carries on when it is enabled again.
void PhysicsWorld::follow(EntityBody& eb)
{
    const bool disabled = !eb.entity.enabled();
    if (disabled == eb.disabled || !b3Body_IsValid(eb.id))
        return;
    eb.disabled = disabled;
    if (disabled)
        b3Body_Disable(eb.id);
    else
        b3Body_Enable(eb.id);
}

PhysicsWorld::Counts PhysicsWorld::countsNow() const
{
    Counts c;
    if (!b3World_IsValid(world_))
        return c;
    c.awake = uint32_t(b3World_GetAwakeBodyCount(world_));
    c.contacts = uint32_t(fxAwakeContacts(world_));
    c.profile = b3World_GetProfile(world_);
#if defined(BOX3D_GPU)
    if (const b3GpuStats g = b3World_GetGpuStats(world_); g.active) {
        c.gpuContacts = uint32_t(g.gpuContacts);
        c.contacts += c.gpuContacts;
        for (int i = 0; i < g.markCount; ++i)
            c.gpuMs += g.markMs[i];
        c.gpuWaitMs = std::max(g.wait - g.idle, 0.0f);  // (not what a paced one left to the renderer)
    }
#endif
    return c;
}

// When the last wait for the GPU was over.
[[maybe_unused]] static std::atomic<uint64_t> s_gpuDone{0};

void PhysicsWorld::runStep(StepResults& r, bool motions)
{
    FX_ZONE_CAT("PhysicsWorld::runStep", Physics);
    const uint64_t t0 = SDL_GetTicksNS();
    r.impacts.clear();
    r.triggers.clear();
    r.motions.clear();
    wake(wakingNow_, kicksNow_);
    g_tasks.count = 0;
    g_tasks.priority = pending_ ? enki::TASK_PRIORITY_MED : enki::TASK_PRIORITY_HIGH;
    b3World_Step(world_, kStep, kSubSteps);
    collectContacts(r.impacts);
    collectTriggers(r.triggers);
    if (motions) {
        collectMotions(r.motions);
        r.counts = countsNow();
    }
    collectMoves(r);
    const uint64_t t1 = SDL_GetTicksNS();
    r.ms = double(t1 - t0) * 1e-6;
#if defined(BOX3D_GPU)
    // (What it took: not the time a paced one left to the renderer.)
    if (const b3GpuStats g = gpuMade_ ? b3World_GetGpuStats(world_) : b3GpuStats{}; g.active) {
        r.ms = std::max(r.ms - double(g.idle), 0.0);
        if (const uint64_t done = s_gpuDone.load(); done > t0)
            r.afterGpuMs = float(double(t1 - done) * 1e-6);
    }
#endif
}

void PhysicsWorld::stepEnd()
{
    settle();
    const uint64_t t0 = SDL_GetTicksNS();
    if (water_ && water_->count())
        applyWater();
    movers();
    runStep(results_, false);
    publish(results_, double(SDL_GetTicksNS() - t0) * 1e-6);
}

// A step's results given out: its events, the bodies' poses, the after-step callback. (A background step's
// bodies may have been removed or put elsewhere since it began.)
void PhysicsWorld::publish(StepResults& r, double mainMs)
{
    FX_ZONE_CAT("PhysicsWorld::publish", Physics);
    const uint64_t t0 = SDL_GetTicksNS();
    const uint64_t launched = pending_ ? launch_ : ~0ull;
    stepImpactsBegin_ = impacts_.size();
    stepTriggersBegin_ = triggers_.size();
    impacts_.insert(impacts_.end(), r.impacts.begin(), r.impacts.end());
    triggers_.insert(triggers_.end(), r.triggers.begin(), r.triggers.end());
    if (pending_) {
        motions_.swap(r.motions);
        ++motionsRevision_;
        counts_ = r.counts;
    }
    ++stepIndex_;
    if ((stepIndex_ & 63) == 0)  // (forget bodies out of the water a while: gone, or dry)
        std::erase_if(wetStep_, [&](const auto& kv) { return kv.second + 2 < stepIndex_; });
    static const uint32_t kPoses = profiler::intern("PhysicsWorld::publish poses", profiler::Category::Physics);
    static const uint32_t kRest = profiler::intern("PhysicsWorld::publish rest", profiler::Category::Physics);
    std::optional<profiler::ScopedZone> zone(std::in_place, kPoses);
    // Many moving in the background: the renderer poses them (those it has a row of already). A move's item
    // is the one of the same number.
    const bool posing = poseAllowed_ && (poseAlways_ || (pending_ && r.moveCount >= (posedBodies_.empty() ? 1024u : 512u)));
#if defined(BOX3D_GPU)
    if (posing && gpuMade_ && r.onGpu > 16384 && r.moves.empty() && !posedDirty_ && posedStep_.items.size() == r.onGpu &&
        posedBodies_.size() == r.onGpu && (!water_ || !water_->count()) && b3World_GetGpuStats(world_).finished == 0) {
        if (SDL_GPUBuffer* shared = static_cast<SDL_GPUBuffer*>(b3World_ShareGpuPoses(world_))) {
            ++posedStep_.step;
            ++posedStep_.revision;
            posedStep_.changed.clear();
            posedStep_.results = shared;
            zone.reset();
            writeEntityBodies(1.0f);
            const double ms = double(SDL_GetTicksNS() - t0) * 1e-6;
            mainMs_ = float(mainMs + ms);
            stepMs_ = pending_ ? float(r.ms + ms) : mainMs_;
            totalMs_ += double(stepMs_);
            pending_ = false;
            if (afterStep_) {
                FX_ZONE_CAT("PhysicsWorld::afterStep", Physics);
                afterStep_();
            }
            if (!kept_.empty()) {
                const uint64_t hash = stateHash();
                auto& slot = stepHashes_[stepIndex_ % stepHashes_.size()];
                if (resimulating_ && slot.first == stepIndex_) {
                    ++rollbackChecks_;
                    if (slot.second != hash)
                        ++rollbackMismatches_;
                }
                slot = {stepIndex_, hash};
                keep();
            }
            return;
        }
    }
#endif
#if defined(BOX3D_GPU)
    const b3GpuPoses poses = r.onGpu && gpuMade_ ? b3World_GetGpuPoses(world_) : b3GpuPoses{};
    const uint32_t onGpu = poses.last ? std::min(r.onGpu, uint32_t(bodies_.size())) : 0;
#else
    const uint32_t onGpu = 0;
#endif
    const auto moveOf = [&](uint32_t i) -> BodyMove {
#if defined(BOX3D_GPU)
        if (i < onGpu) {
            const Body& b = bodies_[i];
            const int at = b.id.index1 - 1;
            if (!b.live || at < 0 || at >= poses.count || poses.last[at].step != poses.step)
                return {kNoBody, {}, {}};
            return {i, b.id, {poses.last[at].p, poses.last[at].q}};
        }
#endif
        return r.moves[i - onGpu];
    };
    const uint32_t moves = onGpu + uint32_t(r.moves.size());
    posedDirty_ = false;
    posedBefore_.swap(posedBodies_);
    posedBodies_.assign(posing ? moves : 0, kNoBody);
    const uint32_t itemsBefore = uint32_t(posedStep_.items.size());
    if (posing || !posedBefore_.empty()) {
        posedStep_.items.resize(posedBodies_.size());
        ++posedStep_.revision;
    }
    ++posedStep_.step;
    posedStep_.changed.clear();
    posedStep_.results = nullptr;
#if defined(BOX3D_GPU)
    if (posing && onGpu)
        posedStep_.results = static_cast<SDL_GPUBuffer*>(b3World_ShareGpuPoses(world_));
#endif
    // Whether the renderer's copy of an item comes to this one by itself (PosedStep::results).
    const auto follows = [&](uint32_t i, const PosedInstance& was) {
        const PosedInstance& p = posedStep_.items[i];
        if (i >= itemsBefore || (p.slot == PosedStep::kNoSlot) != (was.slot == PosedStep::kNoSlot))
            return false;
        if (p.slot == PosedStep::kNoSlot)
            return true;
#if defined(BOX3D_GPU)
        return i < onGpu && !(poses.last[p.body].flags & B3_GPU_POSE_IS_NEWS) && p.slot == was.slot && p.body == was.body &&
               !std::memcmp(p.from, was.to, sizeof(p.from)) && !std::memcmp(p.fromTurn, was.toTurn, sizeof(p.fromTurn)) &&
               !std::memcmp(p.scale, was.scale, sizeof(p.scale));
#else
        return false;
#endif
    };
    // The ECS mirror (per step, not interpolated) is written in place. Nearly all are in one table; each table
    // is told once, by its first.
    ecs_world_t* const world = scene_->world().c_ptr();
    const ecs_entity_t transformId = scene_->world().id<WorldTransform>();
    ecs_table_t* common = nullptr;
    int32_t commonColumn = -1;
    for (uint32_t i = 0; i < moves && !common; ++i)
        if (const uint32_t what = moveOf(i).what; what < bodies_.size() && bodies_[what].live) {
            common = ecs_get_table(world, bodies_[what].entity);
            commonColumn = common ? ecs_table_get_column_index(world, common, transformId) : -1;
        }
    std::mutex mutex;  // (of the rare: tables, and a block's part of the bounds)
    std::vector<std::pair<ecs_table_t*, uint32_t>> tables;
    std::atomic<uint32_t> commonFirst{~0u};
    const auto place = [&](uint32_t i, Body& b, const b3WorldTransform& to) {
        b.was = b.prev = b.curr;  // also for bodies that were inactive before this step
        b.curr = to;
        const fpak::InstanceGpu row = this->row(b, b.curr);
        const ecs_record_t* const record = ecs_record_find(world, b.entity);
        if (!record || !record->table)
            return;
        if (record->table == common && commonColumn >= 0) {
            void* const wt = ecs_record_get_by_column(record, commonColumn, sizeof(WorldTransform));
            std::memcpy(static_cast<WorldTransform*>(wt)->rows, row.world, sizeof(WorldTransform::rows));
            uint32_t first = commonFirst.load(std::memory_order_relaxed);
            while (i < first && !commonFirst.compare_exchange_weak(first, i)) {}
            return;
        }
        WorldTransform* const wt = b.entity.try_get_mut<WorldTransform>();
        if (!wt)
            return;
        std::memcpy(wt->rows, row.world, sizeof(wt->rows));
        std::lock_guard<std::mutex> lock(mutex);
        const auto at = std::find_if(tables.begin(), tables.end(), [&](const auto& t) { return t.first == record->table; });
        if (at == tables.end())
            tables.push_back({record->table, i});
        else
            at->second = std::min(at->second, i);
    };
    constexpr uint32_t kBlock = 1024;
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    moveKinds_.assign(moves, Move::None);
    lowKnown_ = onGpu && water_ && water_->count();
    low_.resize(lowKnown_ ? (moves + kBlock - 1) / kBlock : 0);
    forEach((moves + kBlock - 1) / kBlock, 1, [&](uint32_t block) {
        if (lowKnown_)
            low_[block].clear();
        float from[3] = {1e30f, 1e30f, 1e30f}, to[3] = {-1e30f, -1e30f, -1e30f};
        const auto one = [&](uint32_t i) {
            const BodyMove m = moveOf(i);
            if (posing)
                posedStep_.items[i].slot = PosedStep::kNoSlot;
            if (m.what >= bodies_.size())  // (none, or an entity's)
                return;
            Body& b = bodies_[m.what];
            if (!b.live || !B3_ID_EQUALS(b.id, m.id) || b.placed == launched)
                return;
            if (float(m.to.p.y) < killY_) {
                moveKinds_[i] = Move::Fell;
                return;
            }
            b.movedAt = stepIndex_;
            if (lowKnown_ && float(m.to.p.y) - length(b.half) <= waterTop_ + 1.0f)  // (the sea may rise until it is asked)
                low_[block].push_back(m.what);
            const bool pose = posing && !b.fresh && !b.hidden;
            if (!pose && (b.posed || !b.active)) {
                moveKinds_[i] = Move::Stream;
                return;
            }
            moveKinds_[i] = Move::Done;
            place(i, b, m.to);
            if (!pose)
                return;
            b.posed = i + 1;
            posedBodies_[i] = m.what;
            PosedInstance& p = posedStep_.items[i];
            p.slot = b.slot;
            const float at[3] = {float(b.curr.p.x), float(b.curr.p.y), float(b.curr.p.z)};
            const float reach = length(b.half);  // (its corner)
            for (int a = 0; a < 3; ++a) {
                p.from[a] = float((&b.prev.p.x)[a]);
                p.to[a] = at[a];
                from[a] = std::min(from[a], at[a] - reach);
                to[a] = std::max(to[a], at[a] + reach);
            }
            const float q0[4] = {b.prev.q.v.x, b.prev.q.v.y, b.prev.q.v.z, b.prev.q.s};
            const float q1[4] = {b.curr.q.v.x, b.curr.q.v.y, b.curr.q.v.z, b.curr.q.s};
            packTurn(q0, p.fromTurn);
            packTurn(q1, p.toTurn);
            p.scale[0] = b.scale.x, p.scale[1] = b.scale.y, p.scale[2] = b.scale.z;
            p.body = uint32_t(b.id.index1 - 1);
        };
        std::vector<uint32_t> changed;
        for (uint32_t i = block * kBlock; i < std::min((block + 1) * kBlock, moves); ++i) {
            const PosedInstance was = posing ? posedStep_.items[i] : PosedInstance{};
            one(i);
            if (posedStep_.results && !follows(i, was))
                changed.push_back(i);
        }
        std::lock_guard<std::mutex> lock(mutex);
        posedStep_.changed.insert(posedStep_.changed.end(), changed.begin(), changed.end());
        for (int a = 0; a < 3; ++a) {
            lo[a] = std::min(lo[a], from[a]);
            hi[a] = std::max(hi[a], to[a]);
        }
    });
    if (lo[0] <= hi[0]) {
        std::copy(lo, lo + 3, posedStep_.bounds);
        std::copy(hi, hi + 3, posedStep_.bounds + 3);
    }
    zone.emplace(kRest);
    for (uint32_t i = 0; i < moves; ++i) {
        if (moveKinds_[i] == Move::Done || (moveKinds_[i] == Move::None && i < onGpu))
            continue;
        const BodyMove m = moveOf(i);
        if (moveKinds_[i] == Move::Stream) {
            Body& b = bodies_[m.what];
            unpose(b);
            activate(m.what);
            place(i, b, m.to);
        } else if (moveKinds_[i] == Move::Fell) {
            // Fell out of the world: remove it; extract() hides the slot.
            Body& b = bodies_[m.what];
            unpose(b);
            b.live = false;
            --liveBodies_;
            b3DestroyBody(b.id);
            if (b.entity.is_alive())
                b.entity.destruct();
            removed_.push_back(m.what);
        } else if (m.what != kNoBody && (m.what & kEntityBodyTag)) {
            const size_t index = size_t(m.what & ~kEntityBodyTag);
            if (index >= entityBodies_.size() || !B3_ID_EQUALS(entityBodies_[index].id, m.id) || entityBodies_[index].placed == launched)
                continue;
            EntityBody& eb = entityBodies_[index];
            eb.curr = m.to;
            if (eb.dynamic && float(m.to.p.y) < killY_)
                b3Body_Disable(eb.id);  // fell out of the world: it stays there until Stop
        }
    }
    // (those posed until now and at rest now)
    std::vector<uint32_t> atRest;
    forEach((uint32_t(posedBefore_.size()) + kBlock - 1) / kBlock, 1, [&](uint32_t block) {
        for (size_t i = size_t(block) * kBlock; i < std::min((size_t(block) + 1) * kBlock, posedBefore_.size()); ++i)
            if (const uint32_t index = posedBefore_[i]; index != kNoBody && bodies_[index].posed && bodies_[index].movedAt != stepIndex_) {
                std::lock_guard<std::mutex> lock(mutex);
                atRest.push_back(index);
            }
    });
    std::sort(atRest.begin(), atRest.end());
    for (const uint32_t index : atRest) {
        bodies_[index].prev = bodies_[index].curr;
        unpose(bodies_[index]);
    }
    if (const uint32_t first = commonFirst.load(); first != ~0u)
        tables.push_back({common, first});
    std::sort(tables.begin(), tables.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
    for (const auto& [table, i] : tables)
        if (const Body& b = bodies_[moveOf(i).what]; b.live)
            b.entity.modified<WorldTransform>();
    zone.reset();
    writeEntityBodies(1.0f);  // (this step's poses, for what runs after it and the next step's scripts)
    const double ms = double(SDL_GetTicksNS() - t0) * 1e-6;
    mainMs_ = float(mainMs + ms);
    stepMs_ = pending_ ? float(r.ms + ms) : mainMs_;
    totalMs_ += double(stepMs_);
    pending_ = false;
    if (afterStep_) {
        FX_ZONE_CAT("PhysicsWorld::afterStep", Physics);
        afterStep_();
    }
    if (!kept_.empty()) {  // (rollback: each step's hash, and a step simulated again compared)
        const uint64_t hash = stateHash();
        auto& slot = stepHashes_[stepIndex_ % stepHashes_.size()];
        if (resimulating_ && slot.first == stepIndex_) {
            ++rollbackChecks_;
            if (slot.second != hash)
                ++rollbackMismatches_;
        }
        slot = {stepIndex_, hash};
        keep();  // (the state after the step and its events: where the scripts keep theirs)
    }
}

void PhysicsWorld::setRollbackWindow(uint32_t steps)
{
    settle();
    dropKept();
    kept_.resize(steps);
    stepHashes_.assign(steps ? steps + 2 : 0, {~0ull, 0});
}

void PhysicsWorld::dropKept()
{
    for (Kept& k : kept_) {
        if (k.world)
            fxDestroyPhysicsSnapshot(world_, k.world);
        k = {};
    }
}

void PhysicsWorld::keep()
{
    const uint64_t t0 = SDL_GetTicksNS();
    Kept& k = kept_[stepIndex_ % kept_.size()];
    if (!k.world)
        k.world = fxCreatePhysicsSnapshot();
    keptBytes_ = size_t(fxCapturePhysics(world_, k.world));
    k.step = stepIndex_;
    k.staticRevision = staticRevision_;
    k.entityBodies = entityBodies_;
    k.entityBodyOf = entityBodyOf_;
    k.bodies = bodies_;
    k.pools[0] = pools_[0];
    k.pools[1] = pools_[1];
    k.active = active_;
    k.removed = removed_;
    k.spawnCount = spawnCount_;
    k.wetStep = wetStep_;
    k.joints = joints_;
    keepNs_ += SDL_GetTicksNS() - t0;
    ++keeps_;
}

bool PhysicsWorld::rollbackTo(uint64_t step)
{
    settle();
    if (kept_.empty() || !valid())
        return false;
    const Kept& k = kept_[step % kept_.size()];
    if (k.step != step || !k.world || k.staticRevision != staticRevision_)
        return false;
    const uint64_t t0 = SDL_GetTicksNS();
    if (!fxRestorePhysics(world_, k.world))
        return false;
    entityBodies_ = k.entityBodies;
    entityBodyOf_ = k.entityBodyOf;
    bodies_ = k.bodies;
    liveBodies_ = uint32_t(std::count_if(bodies_.begin(), bodies_.end(), [](const Body& b) { return b.live; }));
    moversStale_ = true;
    pools_[0] = k.pools[0];
    pools_[1] = k.pools[1];
    active_ = k.active;
    removed_ = k.removed;
    spawnCount_ = k.spawnCount;
    wetStep_ = k.wetStep;
    joints_ = k.joints;
    dirtyBodies_.clear();
    stepIndex_ = k.step;
    renderPosed_ = false;
    writeEntityBodies(1.0f);  // (the entities where their bodies were: as the scripts' state is)
    restoreNs_ += SDL_GetTicksNS() - t0;
    ++restores_;
    return true;
}

void PhysicsWorld::rollbackDone()
{
    if (alpha_ < 1.0f) {
        writeEntityBodies(alpha_);
        renderPosed_ = true;
    }
}

// A step simulated again: its events were heard the first time.
void PhysicsWorld::stepOnce()
{
    settle();
    const size_t impacts = impacts_.size(), triggers = triggers_.size(), entries = waterEntries_.size();
    resimulating_ = true;
    stepBegin();
    stepEnd();
    resimulating_ = false;
    impacts_.resize(impacts);
    triggers_.resize(triggers);
    waterEntries_.resize(entries);
}

bool PhysicsWorld::castRay(float3 from, float3 translation, ContactSide& side, float3& point, float3& normal, float& fraction) const
{
    settle();
    if (!b3World_IsValid(world_))
        return false;
    const b3RayResult r = b3World_CastRayClosest(world_, toPos(from), {translation.x, translation.y, translation.z}, b3DefaultQueryFilter());
    if (!r.hit || !b3Shape_IsValid(r.shapeId))
        return false;
    side = sideOf(r.shapeId, r.userMaterialId);
    point = {float(r.point.x), float(r.point.y), float(r.point.z)};
    normal = {r.normal.x, r.normal.y, r.normal.z};
    fraction = r.fraction;
    return true;
}

bool PhysicsWorld::castSphere(float3 from, float radius, float3 translation, ContactSide& side, float3& point, float3& normal,
                              float& fraction, uint64_t* body) const
{
    settle();
    if (!b3World_IsValid(world_))
        return false;
    if (radius <= 0.0f) {
        if (body)
            *body = 0;
        return castRay(from, translation, side, point, normal, fraction);
    }
    struct Closest {
        b3ShapeId shape = b3_nullShapeId;
        b3Pos point = {};
        b3Vec3 normal = {};
        float fraction = 1.0f;
        uint64_t material = 0;
        bool hit = false;
    } closest;
    const b3Vec3 center = {0.0f, 0.0f, 0.0f};
    const b3ShapeProxy proxy = {&center, 1, radius};
    b3World_CastShape(world_, toPos(from), &proxy, {translation.x, translation.y, translation.z}, b3DefaultQueryFilter(),
                      [](b3ShapeId shape, b3Pos p, b3Vec3 n, float f, uint64_t material, int, int, void* context) {
                          Closest& c = *static_cast<Closest*>(context);
                          if (f < c.fraction) {
                              c = {shape, p, n, f, material, true};
                          }
                          return f;  // (clip the cast: only nearer hits from here)
                      },
                      &closest);
    if (!closest.hit || !b3Shape_IsValid(closest.shape))
        return false;
    side = sideOf(closest.shape, closest.material);
    point = {float(closest.point.x), float(closest.point.y), float(closest.point.z)};
    normal = {closest.normal.x, closest.normal.y, closest.normal.z};
    fraction = closest.fraction;
    if (body) {
        const b3BodyId b = b3Shape_GetBody(closest.shape);
        *body = b3Body_GetType(b) == b3_dynamicBody ? b3StoreBodyId(b) : 0;
    }
    return true;
}

void PhysicsWorld::collectTriggers(std::vector<TriggerEvent>& triggers) const
{
    const b3SensorEvents se = b3World_GetSensorEvents(world_);
    const auto add = [&](b3ShapeId sensor, b3ShapeId visitor, bool begin) {
        if (!b3Shape_IsValid(sensor))
            return;
        const ContactSide trigger = sideOf(sensor, 0);
        ContactSide other;
        if (b3Shape_IsValid(visitor))
            other = sideOf(visitor, 0);
        if (trigger.kind == ContactOwner::Entity)
            triggers.push_back({trigger.id, other, begin});
    };
    for (int i = 0; i < se.beginCount; ++i)
        add(se.beginEvents[i].sensorShapeId, se.beginEvents[i].visitorShapeId, true);
    for (int i = 0; i < se.endCount; ++i)
        add(se.endEvents[i].sensorShapeId, se.endEvents[i].visitorShapeId, false);
}

b3BodyId PhysicsWorld::bodyOfEntity(uint64_t entity) const
{
    settle();
    if (const int32_t index = poolBodyOf(entity); index >= 0)
        return bodies_[uint32_t(index)].id;
    if (const auto it = entityBodyOf_.find(entity); it != entityBodyOf_.end() && b3Body_IsValid(entityBodies_[it->second].id))
        return entityBodies_[it->second].id;
    return b3_nullBodyId;
}

bool PhysicsWorld::lastMotion(uint64_t entity, float3& linear, float3& angular) const
{
    // (Between two steps as well, while there is something the next one begins with: asking Box3D would do all of
    // that here first, thousands of pieces woken for one's speed.)
    if (!stepThread_ || (!stepThread_->busy.load() && waking_.empty() && blasts_.empty()))
        return false;
    const int32_t index = poolBodyOf(entity);
    if (index < 0)
        return false;
    const Body& b = bodies_[uint32_t(index)];
    // (Made or enabled since the last step began, or by the one that runs: how it starts.)
    for (const std::vector<Waking>* some : {&waking_, &wakingNow_})
        if (b.waking < some->size())
            if (const Waking& w = (*some)[b.waking]; w.index == uint32_t(index) && (!w.piece || w.serial == b.serial)) {
                linear = w.piece || w.linear ? float3{w.v.x, w.v.y, w.v.z} : float3{};
                angular = w.piece || w.angular ? float3{w.w.x, w.w.y, w.w.z} : float3{};
                return true;
            }
    if (!b.live || b.placed == launch_ || b.touched >= launch_)
        return false;
    if (b.movedAt != stepIndex_) {  // (at rest)
        linear = angular = {0.0f, 0.0f, 0.0f};
        return true;
    }
    constexpr float kRate = 1.0f / kStep;
    linear = {float(b.curr.p.x - b.was.p.x) * kRate, float(b.curr.p.y - b.was.p.y) * kRate, float(b.curr.p.z - b.was.p.z) * kRate};
    const b3Quat turn = b3MulQuat(b.curr.q, b3Conjugate(b.was.q));
    const float twice = (turn.s < 0.0f ? -2.0f : 2.0f) * kRate;
    angular = {turn.v.x * twice, turn.v.y * twice, turn.v.z * twice};
    return true;
}

void PhysicsWorld::touched(uint64_t entity)
{
    if (const int32_t index = poolBodyOf(entity); index >= 0)
        bodies_[uint32_t(index)].touched = launch_ + 1;
}

bool PhysicsWorld::teleport(uint64_t entity, float3 position, const float* rotation)
{
    const b3BodyId id = bodyOfEntity(entity);
    if (!b3Body_IsValid(id))
        return false;
    b3Transform t = b3Body_GetTransform(id);
    t.p = toPos(position);
    if (rotation)
        t.q = b3NormalizeQuat(b3Quat{{rotation[0], rotation[1], rotation[2]}, rotation[3]});
    b3Body_SetTransform(id, t.p, t.q);
    b3Body_SetAwake(id, true);
    const flecs::entity e(scene_->world(), entity);
    if (const int32_t index = poolBodyOf(entity); index >= 0) {
        Body& b = bodies_[uint32_t(index)];
        unpose(b);
        b.prev = b.curr = t;
        b.placed = launch_;
        b.fresh = true;
        posedDirty_ = true;
        activate(uint32_t(index));
        WorldTransform wt = {};
        const fpak::InstanceGpu r = row(b, t);
        std::memcpy(wt.rows, r.world, sizeof(wt.rows));
        e.set<WorldTransform>(wt);
        return true;
    }
    EntityBody& eb = entityBodies_[entityBodyOf_.at(entity)];
    eb.prev = eb.curr = eb.written = b3Body_GetTransform(id);
    eb.placed = launch_;
    // The entity there too (its scale kept; a child's transform under its parent follows), so a
    // kinematic body's target is where it now is.
    const b3Matrix3 m = b3MakeMatrixFromQuat(t.q);
    const float3 cols[3] = {f3(m.cx) * eb.scale.x, f3(m.cy) * eb.scale.y, f3(m.cz) * eb.scale.z};
    float world[3][4];
    for (int r = 0; r < 3; ++r) {
        world[r][0] = (&cols[0].x)[r];
        world[r][1] = (&cols[1].x)[r];
        world[r][2] = (&cols[2].x)[r];
    }
    world[0][3] = position.x, world[1][3] = position.y, world[2][3] = position.z;
    scene_->setWorld(e, world);
    return true;
}

bool PhysicsWorld::setBodyType(uint64_t entity, uint32_t type)
{
    const b3BodyId id = bodyOfEntity(entity);
    if (!b3Body_IsValid(id) || type > 2)
        return false;
    b3Body_SetType(id, type == 2 ? b3_dynamicBody : type == 1 ? b3_kinematicBody : b3_staticBody);
    if (const auto it = entityBodyOf_.find(entity); it != entityBodyOf_.end()) {
        EntityBody& eb = entityBodies_[it->second];
        moversStale_ = true;
        eb.dynamic = type == 2;
        eb.kinematic = type == 1;
        eb.prev = eb.curr = eb.written = b3Body_GetTransform(id);
    }
    return true;
}

bool PhysicsWorld::setGpuContacts(int contacts)
{
    settle();
    gpuLater_ = -1;  // (as told from here on)
    if (contacts < 0)
        gpuMaking_.reset();
    if (!valid() || (contacts < 0 && !gpuMade_))
        return contacts < 0;
#if defined(BOX3D_GPU)
#if defined(__EMSCRIPTEN__)
    // (Its shaders take the browser seconds: the CPU goes on until they are there. useGpuWhenBig)
    if (!gpuMade_ && !(gpuMaking_ && gpuMaking_->done.load())) {
        gpuLater_ = contacts;
        return true;
    }
#endif
    char error[256] = "";
    if (gpuMaking_) {
        if (::GpuDevice* const device = gpuMaking_->take())
            b3World_EnableGpuWith(world_, contacts, device);
        gpuMaking_.reset();
    }
    if (!b3World_EnableGpu(world_, contacts < 0 ? INT_MAX : contacts, error, sizeof(error))) {
        FX_WARN("physics: not on the GPU (%s)", error);
        return false;
    }
    if (!gpuMade_)
        FX_INFO("physics: steps with %d contacts or more run on %s", contacts, b3World_GetGpuStats(world_).device);
    gpuMade_ = true;
    behind_ = contacts >= 0;
    b3World_SetGpuMotionSpeed(world_, kSlowestMotion);
    b3World_KeepGpuHits(world_, true);
    b3SetGpuWaitCallback([](bool begin) {
        static const uint32_t kName = profiler::intern("Physics on the GPU (waiting)", profiler::Category::Wait);
        thread_local std::optional<profiler::ScopedZone> zone;
        begin ? (void)zone.emplace(kName) : zone.reset();
        if (!begin)
            s_gpuDone.store(SDL_GetTicksNS());
    });
    return true;
#else
    FX_INFO("physics: on the CPU (this build has no GPU step)");
    behind_ = false;
    gpuLater_ = contacts;  // (from which on they go on behind the frames: useGpuWhenBig)
    return false;
#endif
}

// Most worlds stay small, where the CPU is faster: they never pay for the GPU's side.
void PhysicsWorld::useGpuWhenBig()
{
    if (gpuLater_ < 0)
        return;
#if defined(BOX3D_GPU)
#if defined(__EMSCRIPTEN__)
    // (After the first frames: they wait for the renderer's shaders, which the browser would compile along with these.)
    const bool may = updates_ > 3;
#else
    const bool may = true;
#endif
    if (!gpuMaking_ && !gpuFailed_) {
        if (!may)
            return;
        if (int64_t(bodies_.size()) * 5 >= gpuLater_ || int64_t(fxAwakeContacts(world_)) * 2 >= gpuLater_)
            gpuMaking_ = std::make_unique<GpuMaking>();
    } else if (gpuMaking_ && gpuMaking_->done.load()) {
        if (gpuMaking_->device) {
            setGpuContacts(gpuLater_);
            return;
        }
        FX_INFO("physics: not on the GPU (%s)", gpuMaking_->error);
        gpuMaking_.reset();
        gpuFailed_ = true;
    }
#endif
    // (No GPU to step on, or not yet: once a big world's steps take longer than the time they are for, they go
    // on behind the frames, which would wait for several in a row. Shorter ones are better waited for: behind the
    // frames one that is done late in a frame is taken up in the next, and time runs slower.)
    if (!behind_ && stepMs_ > 900.0f * kStep && int64_t(fxAwakeContacts(world_)) * 2 >= gpuLater_)
        behind_ = true;
}

// Locks are kept in Box3D itself (a snapshot has them): all three turns as its fixed rotation, anything
// else in a motion lock joint to the world, the locks in its user data.
namespace {
constexpr uintptr_t kLockTag = uintptr_t(0x4c4f434b) << 16;  // "LOCK"
constexpr uint32_t kTurns = 0b111000;

b3JointId lockJointOf(b3BodyId body, uint32_t* locks)
{
    b3JointId joints[64];
    const int n = b3Body_GetJoints(body, joints, 64);
    for (int i = 0; i < n; ++i) {
        const uintptr_t tag = reinterpret_cast<uintptr_t>(b3Joint_GetUserData(joints[i]));
        if (b3Joint_GetType(joints[i]) != b3_motionLockJoint || (tag & ~uintptr_t(63)) != kLockTag)
            continue;
        if (locks)
            *locks = uint32_t(tag & 63);
        return joints[i];
    }
    return b3_nullJointId;
}

// (the joint frees the turn about its z: -1 when it doesn't hold the turns)
int freeTurn(uint32_t locks)
{
    const uint32_t turns = (locks & kTurns) >> 3;
    return turns == 0b110 ? 0 : turns == 0b101 ? 1 : turns == 0b011 ? 2 : -1;
}

// The joint's frame in the world: its z along `axis`, x and y the next two.
b3Quat lockFrame(int axis)
{
    return axis == 0 ? b3Quat{{0.5f, 0.5f, 0.5f}, 0.5f} : axis == 1 ? b3Quat{{-0.5f, -0.5f, -0.5f}, 0.5f} : b3Quat_identity;
}
}  // namespace

uint32_t PhysicsWorld::bodyLocks(b3BodyId body) const
{
    settle();
    uint32_t locks = 0;
    lockJointOf(body, &locks);
    return locks | (b3Body_IsFixedRotation(body) ? kTurns : 0);
}

void PhysicsWorld::setBodyLocks(b3BodyId body, uint32_t locks)
{
    settle();
    locks &= 63;
    if (bodyLocks(body) == locks)
        return;
    if (const b3JointId joint = lockJointOf(body, nullptr); B3_IS_NON_NULL(joint))
        b3DestroyJoint(joint, true);
    const bool noTurns = (locks & kTurns) == kTurns;
    b3Body_SetFixedRotation(body, noTurns);
    const uint32_t held = noTurns ? locks & ~kTurns : locks;
    if (!held)
        return;
    const int axis = freeTurn(held), z = axis < 0 ? 2 : axis;
    b3MotionLockJointDef d = b3DefaultMotionLockJointDef();
    d.base.bodyIdA = worldAnchor_;
    d.base.bodyIdB = body;
    d.base.collideConnected = true;
    d.base.userData = reinterpret_cast<void*>(kLockTag | held);
    d.lockLinearX = (held >> ((z + 1) % 3)) & 1;
    d.lockLinearY = (held >> ((z + 2) % 3)) & 1;
    d.lockLinearZ = (held >> z) & 1;
    d.lockAngularXY = axis >= 0;
    b3CreateMotionLockJoint(world_, &d);
    if (std::none_of(lockedBodies_.begin(), lockedBodies_.end(), [&](b3BodyId b) { return B3_ID_EQUALS(b, body); }))
        lockedBodies_.push_back(body);
}

// The joints hold bodies where they are now: a lock stops movement, it doesn't pull back a body that was moved.
void PhysicsWorld::holdLocks()
{
    for (const b3BodyId body : lockedBodies_) {
        uint32_t locks = 0;
        if (!b3Body_IsValid(body))
            continue;
        const b3JointId joint = lockJointOf(body, &locks);
        if (B3_IS_NULL(joint))
            continue;
        const int axis = freeTurn(locks);
        const b3Quat frame = lockFrame(axis < 0 ? 2 : axis);
        const b3Pos center = b3Body_GetWorldCenter(body);
        b3Joint_SetLocalFrameA(joint, {{float(center.x), float(center.y), float(center.z)}, frame});
        b3Joint_SetLocalFrameB(joint, {b3Body_GetLocalCenter(body), b3InvMulQuat(b3Body_GetRotation(body), frame)});
        if (axis < 0 && (locks & kTurns) && b3Body_IsAwake(body)) {  // (one axis: no joint does that, so the turn is stopped each step)
            b3Vec3 w = b3Body_GetAngularVelocity(body);
            w.x = locks & 8 ? 0.0f : w.x, w.y = locks & 16 ? 0.0f : w.y, w.z = locks & 32 ? 0.0f : w.z;
            b3Body_SetAngularVelocity(body, w);
        }
    }
}

bool PhysicsWorld::addScriptShape(uint64_t entity, ScriptShape shape)
{
    if (shape.kind > 3 || (shape.kind == 3 && shape.points.size() < 12))
        return false;
    scriptShapes_[entity].push_back(std::move(shape));
    if (entityBodiesBuilt_)
        dirtyBodies_.push_back(entity);
    return true;
}

void PhysicsWorld::clearScriptShapes(uint64_t entity)
{
    if (scriptShapes_.erase(entity) && entityBodiesBuilt_)
        dirtyBodies_.push_back(entity);
}

bool PhysicsWorld::addScriptShapes(b3BodyId body, const b3ShapeDef& sd, const std::vector<ScriptShape>& shapes, const float s[3],
                                   float3& half, float3& center)
{
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    const auto grow = [&](float x, float y, float z, float r) {
        const float p[3] = {x, y, z};
        for (int a = 0; a < 3; ++a) {
            lo[a] = std::min(lo[a], p[a] - r);
            hi[a] = std::max(hi[a], p[a] + r);
        }
    };
    const float as[3] = {std::fabs(s[0]), std::fabs(s[1]), std::fabs(s[2])};
    bool made = false;
    for (const ScriptShape& sh : shapes) {
        const b3Quat q = {{sh.rotation[0], sh.rotation[1], sh.rotation[2]}, sh.rotation[3]};
        const b3Vec3 c = {sh.center[0] * s[0], sh.center[1] * s[1], sh.center[2] * s[2]};
        // Points in the entity's space: turned, moved, then scaled with it.
        const auto place = [&](float x, float y, float z) {
            const b3Vec3 r = b3RotateVector(q, {x, y, z});
            return b3Vec3{(r.x + sh.center[0]) * s[0], (r.y + sh.center[1]) * s[1], (r.z + sh.center[2]) * s[2]};
        };
        if (sh.kind == 1) {
            const b3Sphere ball = {c, std::max(sh.size[0], 1e-3f) * std::max({as[0], as[1], as[2]})};
            made |= B3_IS_NON_NULL(b3CreateSphereShape(body, &sd, &ball));
            grow(c.x, c.y, c.z, ball.radius);
        } else if (sh.kind == 2) {
            const float radius = std::max(sh.size[0], 1e-3f) * std::max(as[0], as[2]);
            const float h = std::max(0.5f * sh.size[1] * as[1] - radius, 0.0f);
            const b3Vec3 up = b3RotateVector(q, {0.0f, h, 0.0f});
            const b3Capsule capsule = {{c.x - up.x, c.y - up.y, c.z - up.z}, {c.x + up.x, c.y + up.y, c.z + up.z}, radius};
            made |= B3_IS_NON_NULL(b3CreateCapsuleShape(body, &sd, &capsule));
            grow(capsule.center1.x, capsule.center1.y, capsule.center1.z, radius);
            grow(capsule.center2.x, capsule.center2.y, capsule.center2.z, radius);
        } else {
            std::vector<b3Vec3> points;
            if (sh.kind == 3) {
                for (size_t i = 0; i + 2 < sh.points.size(); i += 3)
                    points.push_back(place(sh.points[i], sh.points[i + 1], sh.points[i + 2]));
            } else {  // a box: its 8 corners (a hull: turned and scaled exactly)
                for (int k = 0; k < 8; ++k)
                    points.push_back(place((k & 1 ? 0.5f : -0.5f) * sh.size[0], (k & 2 ? 0.5f : -0.5f) * sh.size[1],
                                           (k & 4 ? 0.5f : -0.5f) * sh.size[2]));
            }
            b3HullData* hull = points.size() >= 4 ? b3CreateHull(points.data(), int(points.size()), 64) : nullptr;
            if (!hull) {
                FX_WARN("physics: a script's hull of %zu points is not a solid (flat, or too few points)", points.size());
                continue;
            }
            made |= B3_IS_NON_NULL(b3CreateHullShape(body, &sd, hull));  // (Box3D keeps its own copy)
            b3DestroyHull(hull);
            for (const b3Vec3& p : points)
                grow(p.x, p.y, p.z, 0.0f);
        }
    }
    if (made) {
        half = {0.5f * (hi[0] - lo[0]), 0.5f * (hi[1] - lo[1]), 0.5f * (hi[2] - lo[2])};
        center = {0.5f * (hi[0] + lo[0]), 0.5f * (hi[1] + lo[1]), 0.5f * (hi[2] + lo[2])};
    }
    return made;
}

bool PhysicsWorld::rebuild(uint64_t entity)
{
    settle();
    if (!valid() || !entityBodiesBuilt_ || poolBodyOf(entity) >= 0)
        return false;
    const flecs::entity e(scene_->world(), entity);
    const bool alive = scene_->world().is_alive(entity);
    const auto it = entityBodyOf_.find(entity);
    int32_t index = -1;
    if (it != entityBodyOf_.end()) {
        index = int32_t(it->second);
        EntityBody& eb = entityBodies_[it->second];
        if (b3Body_IsValid(eb.id))
            b3DestroyBody(eb.id);  // (its joints with it)
        eb.id = b3_nullBodyId;
        eb.dynamic = eb.kinematic = eb.floats = false;
    }
    if (!alive || (!e.has<PhysicsBody>() && !e.has<Collider>()))
        return it != entityBodyOf_.end();
    const Collider* c = e.try_get<Collider>();
    addEntityBody(e, e.try_get<PhysicsBody>(), c ? *c : Collider{}, index);
    return true;
}

namespace {
b3QueryFilter queryFilter(const QueryFilter& f)
{
    b3QueryFilter q = b3DefaultQueryFilter();
    q.maskBits = f.layers;  // (shapes' categories: their layers' bits)
    return q;
}

// A query shape as Box3D's proxy, relative to its position.
struct Proxy {
    b3Vec3 points[8];
    b3ShapeProxy proxy = {};
};
Proxy proxyOf(const QueryShape& s)
{
    Proxy p;
    const b3Quat q = b3NormalizeQuat(b3Quat{{s.rotation[0], s.rotation[1], s.rotation[2]}, s.rotation[3]});
    if (s.type == QueryShape::Box) {
        int n = 0;
        for (int i = 0; i < 8; ++i)
            p.points[n++] = b3RotateVector(q, {i & 1 ? s.size.x : -s.size.x, i & 2 ? s.size.y : -s.size.y, i & 4 ? s.size.z : -s.size.z});
        p.proxy = {p.points, 8, 0.0f};
    } else if (s.type == QueryShape::Capsule) {
        const float half = std::max(0.5f * s.size.y - s.size.x, 0.0f);
        p.points[0] = b3RotateVector(q, {0.0f, -half, 0.0f});
        p.points[1] = b3RotateVector(q, {0.0f, half, 0.0f});
        p.proxy = {p.points, 2, s.size.x};
    } else {
        p.points[0] = {0.0f, 0.0f, 0.0f};
        p.proxy = {p.points, 1, s.size.x};
    }
    return p;
}

// The nearest hit of a cast, passing through an entity's shapes.
struct Nearest {
    uint64_t ignore = 0;
    b3ShapeId shape = b3_nullShapeId;
    b3Pos point = {};
    b3Vec3 normal = {};
    float fraction = 1.0f;
    uint64_t material = 0;
    bool hit = false;
};
float nearestHit(b3ShapeId shape, b3Pos p, b3Vec3 n, float f, uint64_t material, int, int, void* context)
{
    Nearest& c = *static_cast<Nearest*>(context);
    const uint64_t data = uint64_t(reinterpret_cast<uintptr_t>(b3Shape_GetUserData(shape)));
    if (c.ignore && ContactOwner(data >> 62) == ContactOwner::Entity && (data & ((uint64_t(1) << 62) - 1)) == c.ignore)
        return -1.0f;  // (passed through)
    if (b3Shape_IsSensor(shape))
        return -1.0f;  // (triggers are not hit)
    if (f < c.fraction)
        c = {c.ignore, shape, p, n, f, material, true};
    return f;
}
}  // namespace

bool PhysicsWorld::castRayFiltered(float3 from, float3 translation, const QueryFilter& filter, ContactSide& side, float3& point,
                                   float3& normal, float& fraction) const
{
    settle();
    if (!b3World_IsValid(world_))
        return false;
    Nearest nearest;
    nearest.ignore = filter.ignore;
    b3World_CastRay(world_, toPos(from), {translation.x, translation.y, translation.z}, queryFilter(filter), nearestHit, &nearest);
    if (!nearest.hit || !b3Shape_IsValid(nearest.shape))
        return false;
    side = sideOf(nearest.shape, nearest.material);
    point = {float(nearest.point.x), float(nearest.point.y), float(nearest.point.z)};
    normal = {nearest.normal.x, nearest.normal.y, nearest.normal.z};
    fraction = nearest.fraction;
    return true;
}

bool PhysicsWorld::castShape(const QueryShape& shape, float3 translation, const QueryFilter& filter, ContactSide& side, float3& point,
                             float3& normal, float& fraction) const
{
    settle();
    if (!b3World_IsValid(world_))
        return false;
    const Proxy p = proxyOf(shape);
    Nearest nearest;
    nearest.ignore = filter.ignore;
    b3World_CastShape(world_, toPos(shape.position), &p.proxy, {translation.x, translation.y, translation.z}, queryFilter(filter),
                      nearestHit, &nearest);
    if (!nearest.hit || !b3Shape_IsValid(nearest.shape))
        return false;
    side = sideOf(nearest.shape, nearest.material);
    point = {float(nearest.point.x), float(nearest.point.y), float(nearest.point.z)};
    normal = {nearest.normal.x, nearest.normal.y, nearest.normal.z};
    fraction = nearest.fraction;
    return true;
}

int PhysicsWorld::overlap(const QueryShape& shape, const QueryFilter& filter, uint64_t* out, int capacity) const
{
    settle();
    if (!b3World_IsValid(world_))
        return 0;
    struct Found {
        uint64_t ignore;
        std::vector<uint64_t> entities;
    } found{filter.ignore, {}};
    const Proxy p = proxyOf(shape);
    b3World_OverlapShape(world_, toPos(shape.position), &p.proxy, queryFilter(filter),
                         [](b3ShapeId s, void* context) {
                             Found& f = *static_cast<Found*>(context);
                             const uint64_t data = uint64_t(reinterpret_cast<uintptr_t>(b3Shape_GetUserData(s)));
                             const uint64_t id = data & ((uint64_t(1) << 62) - 1);
                             if (ContactOwner(data >> 62) == ContactOwner::Entity && id != f.ignore &&
                                 std::find(f.entities.begin(), f.entities.end(), id) == f.entities.end())
                                 f.entities.push_back(id);
                             return true;
                         },
                         &found);
    for (int i = 0; out && i < capacity && size_t(i) < found.entities.size(); ++i)
        out[i] = found.entities[size_t(i)];
    return int(found.entities.size());
}

CharacterMove PhysicsWorld::moveCharacter(float3 position, float radius, float height, float stepHeight, float maxSlopeCos, float3 delta,
                                          const QueryFilter& filter) const
{
    settle();
    CharacterMove result = {position, false, {0, 1, 0}, {}, false};
    if (!b3World_IsValid(world_) || radius <= 0.0f)
        return result;
    height = std::max(height, 2.0f * radius);
    const b3Capsule capsule = {{0.0f, radius, 0.0f}, {0.0f, height - radius, 0.0f}, radius};
    struct Planes {
        uint64_t ignore;
        float maxSlopeCos;
        b3CollisionPlane planes[32];
        ContactSide sides[32];
        int count = 0;
        const PhysicsWorld* world;
    } planes{filter.ignore, maxSlopeCos, {}, {}, 0, this};
    const b3QueryFilter q = queryFilter(filter);
    const auto mine = [](b3ShapeId shape, void* context) {
        const uint64_t ignore = *static_cast<const uint64_t*>(context);
        const uint64_t data = uint64_t(reinterpret_cast<uintptr_t>(b3Shape_GetUserData(shape)));
        return !b3Shape_IsSensor(shape) &&
               !(ignore && ContactOwner(data >> 62) == ContactOwner::Entity && (data & ((uint64_t(1) << 62) - 1)) == ignore);
    };
    const auto collide = [&](float3 at) {
        planes.count = 0;
        b3World_CollideMover(world_, toPos(at), &capsule, q,
                             [](b3ShapeId shape, const b3PlaneResult* results, int count, void* context) {
                                 Planes& p = *static_cast<Planes*>(context);
                                 const uint64_t data = uint64_t(reinterpret_cast<uintptr_t>(b3Shape_GetUserData(shape)));
                                 if (b3Shape_IsSensor(shape) ||
                                     (p.ignore && ContactOwner(data >> 62) == ContactOwner::Entity &&
                                      (data & ((uint64_t(1) << 62) - 1)) == p.ignore))
                                     return true;
                                 for (int i = 0; i < count && p.count < 32; ++i) {
                                     p.planes[p.count] = {results[i].plane, FLT_MAX, 0.0f, true};
                                     p.sides[p.count++] = p.world->sideOf(shape, 0);
                                 }
                                 return true;
                             },
                             &planes);
    };
    // Slides toward `target` (absolute), as Box3D's mover sample does: collide, solve, cast.
    const auto slide = [&](float3 from, float3 target) {
        float3 at = from;
        for (int iteration = 0; iteration < 5; ++iteration) {
            collide(at);
            const b3Vec3 want = {target.x - at.x, target.y - at.y, target.z - at.z};
            const b3PlaneSolverResult solved = b3SolvePlanes(want, planes.planes, planes.count);
            uint64_t ignore = filter.ignore;
            const float f = b3World_CastMover(world_, toPos(at), &capsule, solved.delta, q, mine, &ignore);
            const float3 step = {solved.delta.x * f, solved.delta.y * f, solved.delta.z * f};
            at = at + step;
            // (All of the solved move taken: what's left the planes block, so another pass would
            // find nothing more; stopping saves its two queries.)
            if (f >= 1.0f || length(step) < 1e-4f)
                break;
        }
        return at;
    };
    const auto groundAt = [&](float3 at, ContactSide& side, float3& normal) {
        collide(at - float3{0.0f, 0.05f, 0.0f});  // (a little lower: the planes of what it stands on)
        bool found = false;
        for (int i = 0; i < planes.count; ++i) {
            const b3Vec3 n = planes.planes[i].plane.normal;
            if (n.y >= maxSlopeCos && (!found || n.y > normal.y)) {
                normal = {n.x, n.y, n.z};
                side = planes.sides[i];
                found = true;
            }
        }
        return found;
    };

    const float3 horizontal = {delta.x, 0.0f, delta.z};
    float3 at = slide(position, position + delta);
    // Blocked going sideways: a step? Up by the step height, then a radius further than the move to
    // find walkable ground there (an edge the capsule's round bottom can't reach this move); if
    // there is, no lower than here, the move is taken at that height.
    if (stepHeight > 0.0f && length(horizontal) > 1e-4f) {
        const float3 dir = normalize(horizontal);
        const float3 gotten = at - position;
        const float along = dot(float3{gotten.x, 0.0f, gotten.z}, dir);
        if (along < length(horizontal) * 0.9f) {
            const float3 up = slide(position, position + float3{0.0f, stepHeight, 0.0f});
            const float3 probe = slide(up, up + horizontal + dir * radius);
            const float3 landed = slide(probe, probe - float3{0.0f, up.y - position.y + 0.05f, 0.0f});
            ContactSide side;
            float3 normal;
            // (Landing no lower than here: a step, or the rest of one it is crossing, its round bottom
            // not over the step yet.)
            if (dot(probe - up, dir) > along + 1e-3f && landed.y > position.y - 0.01f && groundAt(landed, side, normal)) {
                const float3 over = slide(up, up + horizontal);
                at = slide(over, float3{over.x, landed.y, over.z});
            } else {
                result.blocked = true;
            }
        }
    }
    // Walking down a slope or off a step: snapped to the ground below (within the step height).
    ContactSide side;
    float3 normal = {0, 1, 0};
    bool grounded = groundAt(at, side, normal);
    if (!grounded && delta.y <= 0.0f && stepHeight > 0.0f) {
        const float3 down = slide(at, at - float3{0.0f, stepHeight, 0.0f});
        const float3 moved = down - at;  // (straight down only: not slid off an edge it is crossing)
        if (std::fabs(moved.x) + std::fabs(moved.z) < 0.01f && groundAt(down, side, normal)) {
            at = down;
            grounded = true;
        }
    }
    result.grounded = grounded;
    if (result.grounded) {
        result.groundNormal = normal;
        result.ground = side;
    }
    result.position = at;
    return result;
}

uint64_t PhysicsWorld::createJoint(JointType type, uint64_t a, uint64_t b, const JointSettings& js)
{
    const b3BodyId ba = bodyOfEntity(a), bb = b ? bodyOfEntity(b) : worldAnchor_;
    if (!b3Body_IsValid(ba) || !b3Body_IsValid(bb))
        return 0;
    // Frames at the anchor, their X (slider, wheel) or Z (hinge) along the axis, in each body's space.
    const float3 axis = length(js.axis) > 1e-6f ? normalize(js.axis) : float3{0, 1, 0};
    const auto turnTo = [](float3 from, float3 to) {  // the shortest turn of `from` onto `to`
        const float d = dot(from, to);
        if (d < -0.9999f)
            return std::fabs(from.x) < 0.9f ? b3Quat{{1.0f, 0.0f, 0.0f}, 0.0f} : b3Quat{{0.0f, 1.0f, 0.0f}, 0.0f};
        const float3 c = cross(from, to);
        return b3NormalizeQuat(b3Quat{{c.x, c.y, c.z}, 1.0f + d});
    };
    const b3Quat worldFrame = turnTo(type == JointType::Hinge ? float3{0, 0, 1} : float3{1, 0, 0}, axis);
    const auto local = [&](b3BodyId body, float3 point) {
        const b3Transform t = b3Body_GetTransform(body);
        b3Transform f;
        f.p = b3Body_GetLocalPoint(body, toPos(point));
        f.q = b3InvMulQuat(t.q, worldFrame);
        return f;
    };
    b3JointDef base = b3DefaultRevoluteJointDef().base;
    base.bodyIdA = ba;
    base.bodyIdB = bb;
    base.localFrameA = local(ba, js.anchor);
    base.localFrameB = local(bb, type == JointType::Distance ? js.anchorB : js.anchor);
    base.collideConnected = js.collide;
    b3JointId id = b3_nullJointId;
    switch (type) {
    case JointType::Fixed: {
        b3WeldJointDef d = b3DefaultWeldJointDef();
        d.base = base;
        d.linearHertz = d.angularHertz = js.spring;
        d.linearDampingRatio = d.angularDampingRatio = js.damping;
        id = b3CreateWeldJoint(world_, &d);
        break;
    }
    case JointType::Hinge: {
        b3RevoluteJointDef d = b3DefaultRevoluteJointDef();
        d.base = base;
        d.enableLimit = js.limit, d.lowerAngle = js.lower, d.upperAngle = js.upper;
        d.enableMotor = js.motor, d.motorSpeed = js.motorSpeed, d.maxMotorTorque = js.motorMax;
        d.enableSpring = js.spring > 0.0f, d.hertz = js.spring, d.dampingRatio = js.damping;
        id = b3CreateRevoluteJoint(world_, &d);
        break;
    }
    case JointType::Ball: {
        b3SphericalJointDef d = b3DefaultSphericalJointDef();
        d.base = base;
        id = b3CreateSphericalJoint(world_, &d);
        break;
    }
    case JointType::Slider: {
        b3PrismaticJointDef d = b3DefaultPrismaticJointDef();
        d.base = base;
        d.enableLimit = js.limit, d.lowerTranslation = js.lower, d.upperTranslation = js.upper;
        d.enableMotor = js.motor, d.motorSpeed = js.motorSpeed, d.maxMotorForce = js.motorMax;
        d.enableSpring = js.spring > 0.0f, d.hertz = js.spring, d.dampingRatio = js.damping;
        id = b3CreatePrismaticJoint(world_, &d);
        break;
    }
    case JointType::Distance: {
        b3DistanceJointDef d = b3DefaultDistanceJointDef();
        d.base = base;
        d.length = std::max(length(js.anchorB - js.anchor), 0.005f);
        d.enableLimit = js.limit, d.minLength = js.lower, d.maxLength = js.upper;
        d.enableSpring = js.spring > 0.0f, d.hertz = js.spring, d.dampingRatio = js.damping;
        d.enableMotor = js.motor, d.motorSpeed = js.motorSpeed, d.maxMotorForce = js.motorMax;
        id = b3CreateDistanceJoint(world_, &d);
        break;
    }
    case JointType::Wheel: {
        b3WheelJointDef d = b3DefaultWheelJointDef();
        d.base = base;
        d.enableSpinMotor = js.motor, d.spinSpeed = js.motorSpeed, d.maxSpinTorque = js.motorMax;
        d.enableSuspensionSpring = js.spring > 0.0f, d.suspensionHertz = js.spring, d.suspensionDampingRatio = js.damping;
        id = b3CreateWheelJoint(world_, &d);
        break;
    }
    }
    if (!b3Joint_IsValid(id))
        return 0;
    b3Body_SetAwake(ba, true);
    joints_.push_back(id);
    return b3StoreJointId(id);
}

bool PhysicsWorld::destroyJoint(uint64_t joint)
{
    settle();
    const b3JointId id = b3LoadJointId(joint);
    if (!joint || !b3Joint_IsValid(id))
        return false;
    b3DestroyJoint(id, true);
    return true;
}

void PhysicsWorld::setJointMotor(uint64_t joint, float speed, float maxForce)
{
    settle();
    const b3JointId id = b3LoadJointId(joint);
    if (!joint || !b3Joint_IsValid(id))
        return;
    switch (b3Joint_GetType(id)) {
    case b3_revoluteJoint:
        b3RevoluteJoint_EnableMotor(id, true), b3RevoluteJoint_SetMotorSpeed(id, speed), b3RevoluteJoint_SetMaxMotorTorque(id, maxForce);
        break;
    case b3_prismaticJoint:
        b3PrismaticJoint_EnableMotor(id, true), b3PrismaticJoint_SetMotorSpeed(id, speed), b3PrismaticJoint_SetMaxMotorForce(id, maxForce);
        break;
    case b3_wheelJoint:
        b3WheelJoint_EnableSpinMotor(id, true), b3WheelJoint_SetSpinMotorSpeed(id, speed), b3WheelJoint_SetMaxSpinTorque(id, maxForce);
        break;
    case b3_distanceJoint:
        b3DistanceJoint_EnableMotor(id, true), b3DistanceJoint_SetMotorSpeed(id, speed), b3DistanceJoint_SetMaxMotorForce(id, maxForce);
        break;
    default: break;
    }
    b3Body_SetAwake(b3Joint_GetBodyA(id), true);
}

void PhysicsWorld::clearJoints()
{
    settle();
    for (const b3JointId id : joints_)
        if (b3Joint_IsValid(id))
            b3DestroyJoint(id, false);
    joints_.clear();
}

float3 PhysicsWorld::gravity() const
{
    return valid() ? gravity_ : float3{};
}

void PhysicsWorld::setGravity(float3 g)
{
    settle();
    gravity_ = g;
    if (valid())
        b3World_SetGravity(world_, {g.x, g.y, g.z});
}

void PhysicsWorld::applyImpulse(uint64_t body, float3 impulse, float3 point)
{
    settle();
    if (!body || !b3World_IsValid(world_))
        return;
    const b3BodyId b = b3LoadBodyId(body);
    if (b3Body_IsValid(b))
        b3Body_ApplyLinearImpulse(b, {impulse.x, impulse.y, impulse.z}, toPos(point), true);
}

ContactSide PhysicsWorld::sideOf(b3ShapeId shape, uint64_t userMaterial) const
{
    ContactSide side;
    const uint64_t data = uint64_t(reinterpret_cast<uintptr_t>(b3Shape_GetUserData(shape)));
    side.kind = ContactOwner(data >> 62);
    side.id = data & ((uint64_t(1) << 62) - 1);
    side.material = uint32_t(userMaterial);
    const b3BodyId body = b3Shape_GetBody(shape);
    side.mass = b3Body_GetType(body) == b3_dynamicBody ? b3Body_GetMass(body) : 0.0f;
    return side;
}

// After a step on the GPU the bodies' poses are there side by side, by Box3D's number of the body: publish reads
// them there. Else Box3D lists those that moved.
void PhysicsWorld::collectMoves(StepResults& r) const
{
    FX_ZONE_CAT("PhysicsWorld::collectMoves", Physics);
    r.moves.clear();
    r.moveCount = r.onGpu = 0;
#if defined(BOX3D_GPU)
    if (gpuMade_ && b3World_HasGpuPoses(world_)) {
        if (bodies_.size() > 16384 && movers_.empty() && !posedDirty_) {
            r.onGpu = uint32_t(bodies_.size());
            r.moveCount = uint32_t(b3World_GetAwakeBodyCount(world_));
            return;
        }
        if (const b3GpuPoses poses = b3World_GetGpuPoses(world_); poses.last) {
            const auto find = [&](b3BodyId id) {
                const int i = id.index1 - 1;
                return i >= 0 && i < poses.count && poses.last[i].step == poses.step ? poses.last + i : nullptr;
            };
            r.onGpu = uint32_t(bodies_.size());
            r.moveCount = uint32_t(b3World_GetAwakeBodyCount(world_));
            for (const uint32_t i : movers_)  // (as they were when the step began: nothing changes them meanwhile)
                if (const EntityBody& eb = entityBodies_[i]; eb.dynamic || eb.kinematic)
                    if (const b3GpuPose* const p = find(eb.id)) {
                        r.moves.push_back({uint32_t(kEntityBodyTag | i), eb.id, {p->p, p->q}});
                    }
            return;
        }
    }
#endif
    const b3BodyEvents events = b3World_GetBodyEvents(world_);
    r.moves.resize(size_t(events.moveCount));
    r.moveCount = uint32_t(events.moveCount);
    for (int i = 0; i < events.moveCount; ++i) {
        const b3BodyMoveEvent& m = events.moveEvents[i];
        r.moves[size_t(i)] = {uint32_t(uintptr_t(m.userData)), m.bodyId, m.transform};
    }
}

void PhysicsWorld::collectContacts(std::vector<PhysicsImpact>& impacts) const
{
    FX_ZONE_CAT("PhysicsWorld::collectContacts", Physics);
    const b3ContactEvents ce = b3World_GetContactEvents(world_);
    int onGpu = 0;
#if defined(BOX3D_GPU)
    onGpu = gpuMade_ ? b3World_GetGpuHitCount(world_) : 0;
#endif
    const size_t first = impacts.size(), count = size_t(ce.hitCount + onGpu);
    impacts.resize(first + count);
    std::vector<uint8_t> valid(count);
    forEach(uint32_t(count), 128, [&](uint32_t i) {
        b3ContactHitEvent h;
        if (int(i) < ce.hitCount)
            h = ce.hitEvents[i];
#if defined(BOX3D_GPU)
        else if (!b3World_GetGpuHit(world_, int(i) - ce.hitCount, &h))
            return;
#endif
        if (!b3Shape_IsValid(h.shapeIdA) || !b3Shape_IsValid(h.shapeIdB))
            return;
        valid[i] = 1;
        impacts[first + i] = {{float(h.point.x), float(h.point.y), float(h.point.z)}, {h.normal.x, h.normal.y, h.normal.z}, h.approachSpeed,
                              sideOf(h.shapeIdA, h.userMaterialIdA), sideOf(h.shapeIdB, h.userMaterialIdB), pairKey(h.shapeIdA, h.shapeIdB)};
    });
    size_t to = first;
    for (size_t i = 0; i < valid.size(); ++i)
        if (valid[i])
            impacts[to++] = impacts[first + i];
    impacts.resize(to);
}

// Touching contacts: how fast they slide along each other, or roll. They are for sounds, which come of few of
// the fastest: none of slower ones, and in a heap falling apart only so many are looked at.
void PhysicsWorld::collectMotions(std::vector<PhysicsContactMotion>& motions)
{
    FX_ZONE_CAT("PhysicsWorld::collectMotions", Physics);
    constexpr size_t kMost = 512;
    constexpr int kBlock = 2048;
    constexpr size_t kBlocksAtOnce = 8;  // (a big heap's others wait for their turn)
    const int slots = fxAwakeContacts(world_) > 0 ? fxContactSlots(world_) : 0;  // (on the GPU there are none here)
    std::vector<std::vector<fxMovingContact>>& blocks = movingBlocks_;
    blocks.resize(size_t((slots + kBlock - 1) / kBlock));
    const size_t most = std::max(kMost * 2 / std::max(blocks.size(), size_t(1)), size_t(64));  // of one block
    const size_t now = std::min(blocks.size(), std::max(kBlocksAtOnce, blocks.size() / 4));
    const auto faster = [](const fxMovingContact& a, const fxMovingContact& b) {
        return a.speed != b.speed ? a.speed > b.speed : a.id.index1 < b.id.index1;
    };
    const auto keepFastest = [&](std::vector<fxMovingContact>& v, size_t count) {
        if (v.size() > count) {
            std::nth_element(v.begin(), v.begin() + ptrdiff_t(count), v.end(), faster);
            v.resize(count);
        }
    };
    forEach(uint32_t(now), 1, [&](uint32_t i) {
        const size_t block = (movingTurn_ + i) % blocks.size();
        const int begin = int(block) * kBlock, end = std::min(begin + kBlock, slots);
        fxMovingContact found[kBlock];
        blocks[block].assign(found, found + fxMovingContacts(world_, kSlowestMotion, begin, end, found));
        keepFastest(blocks[block], most);
    });
    movingTurn_ = blocks.empty() ? 0 : (movingTurn_ + now) % blocks.size();
    std::vector<fxMovingContact> fastest;
    for (const std::vector<fxMovingContact>& f : blocks)
        fastest.insert(fastest.end(), f.begin(), f.end());
    keepFastest(fastest, kMost);
    std::sort(fastest.begin(), fastest.end(), [](const auto& a, const auto& b) { return a.id.index1 < b.id.index1; });
    std::vector<PhysicsContactMotion> moving(fastest.size());
    std::vector<uint8_t> valid(fastest.size());
    // (those looked at some steps ago may be gone)
    forEach(uint32_t(moving.size()), 256,
            [&](uint32_t i) { valid[i] = b3Contact_IsValid(fastest[i].id) && contactMotion(fastest[i].id, moving[i]); });
    motions.clear();
    for (size_t i = 0; i < moving.size(); ++i)
        if (valid[i])
            motions.push_back(moving[i]);

#if defined(BOX3D_GPU)
    // The contacts that are on the GPU: it sends the moving ones back with the step.
    if (gpuMade_) {
        std::vector<b3GpuMotion> found(1024);
        found.resize(size_t(b3World_GetGpuMotions(world_, found.data(), int(found.size()))));
        std::sort(found.begin(), found.end(),
                  [](const b3GpuMotion& a, const b3GpuMotion& b) { return pairKey(a.shapeIdA, a.shapeIdB) < pairKey(b.shapeIdA, b.shapeIdB); });
        const size_t first = motions.size();
        motions.resize(first + found.size());
        forEach(uint32_t(found.size()), 64, [&](uint32_t i) {
            const b3GpuMotion& f = found[i];
            PhysicsContactMotion& motion = motions[first + i];
            motion = {};
            motion.contact = pairKey(f.shapeIdA, f.shapeIdB) | (uint64_t(1) << 63);  // (not one of contactKey's)
            motion.point = {f.point.x, f.point.y, f.point.z};
            motion.slip = f.slip;
            motion.force = std::max(f.impulse, 0.0f) / kStep;
            motion.a = sideOf(f.shapeIdA, 0);
            motion.b = sideOf(f.shapeIdB, 0);
            findRoll(f.shapeIdA, f.shapeIdB, motion);
        });
    }
#endif
}

bool PhysicsWorld::contactMotion(b3ContactId id, PhysicsContactMotion& motion) const
{
    const b3ContactData d = b3Contact_GetData(id);
    if (d.manifoldCount <= 0 || !b3Shape_IsValid(d.shapeIdA) || !b3Shape_IsValid(d.shapeIdB))
        return false;
    const b3Manifold& m = d.manifolds[0];
    if (m.pointCount <= 0)
        return false;
    const b3BodyId ba = b3Shape_GetBody(d.shapeIdA), bb = b3Shape_GetBody(d.shapeIdB);
    float impulse = 0.0f;
    float3 anchor = {0, 0, 0};
    for (int p = 0; p < m.pointCount; ++p) {
        impulse += m.points[p].normalImpulse;
        anchor = anchor + float3{m.points[p].anchorA.x, m.points[p].anchorA.y, m.points[p].anchorA.z} * (1.0f / float(m.pointCount));
    }
    const b3Pos origin = b3Body_GetPosition(ba);
    const float3 point = float3{float(origin.x), float(origin.y), float(origin.z)} + anchor;
    const float3 n = {m.normal.x, m.normal.y, m.normal.z};
    const b3Vec3 va = b3Body_GetWorldPointVelocity(ba, toPos(point)), vb = b3Body_GetWorldPointVelocity(bb, toPos(point));
    float3 rel = {va.x - vb.x, va.y - vb.y, va.z - vb.z};
    rel = rel - n * dot(rel, n);
    motion.contact = contactKey(id);
    motion.point = point;
    motion.slip = length(rel);
    motion.roll = 0.0f;
    motion.force = std::max(impulse, 0.0f) / kStep;
    motion.a = sideOf(d.shapeIdA, 0);
    motion.b = sideOf(d.shapeIdB, 0);
    findRoll(d.shapeIdA, d.shapeIdB, motion);
    return true;
}

// A ball rolls when its surface keeps pace with the ground (little slip at the contact).
void PhysicsWorld::findRoll(b3ShapeId a, b3ShapeId b, PhysicsContactMotion& motion) const
{
    for (const b3ShapeId shape : {a, b}) {
        if (b3Shape_GetType(shape) != b3_sphereShape)
            continue;
        const b3BodyId body = b3Shape_GetBody(shape);
        if (b3Body_GetType(body) != b3_dynamicBody)
            continue;
        const b3Vec3 w = b3Body_GetAngularVelocity(body);
        const float rolling = std::sqrt(w.x * w.x + w.y * w.y + w.z * w.z) * b3Shape_GetSphere(shape).radius;
        if (rolling > 0.05f && motion.slip < 0.25f * rolling + 0.05f) {
            motion.roll = rolling;
            motion.slip = 0.0f;
        }
    }
}

bool PhysicsWorld::stepUnderWay() const { return stepThread_ && stepThread_->busy.load(); }

uint64_t PhysicsWorld::stateHash() const
{
    settle();
    if (!b3World_IsValid(world_))
        return 0;
#if defined(BOX3D_GPU)
    if (gpuMade_ && b3World_HasGpuPoses(world_))
        return b3World_GetGpuStateHash(world_);
#endif
    return b3HashWorldState(b3GetWorldFromId(world_));
}

// A step's results are for the next one's beginning. The GPU has that long for it: run at once, it took most of
// the GPU from the one or two frames it fell on, which took twice as long as those after them.
void PhysicsWorld::pace(float frame)
{
#if defined(BOX3D_GPU)
    if (!gpuMade_)
        return;
    paceMargin_ = std::max(paceMargin_ - 0.03f, 0.5f);  // (one in some fifteen may be late: its poses hold still for a frame)
    // (The frame that needs them is the first one a step's time from where this one should have begun.)
    const float frames = std::ceil(std::max(kStep - accumulator_, 0.0f) / std::max(frame, 1e-4f) - 0.05f);
    const float ms = frames * frame * realTime_ * 1000.0f - results_.afterGpuMs - paceMargin_;
    paced_ = pace_ && frame < 0.6f * kStep && ms > 3.0f;
    b3World_SetGpuPace(world_, paced_ ? ms : 0.0f);
#else
    (void)frame;
#endif
}

void PhysicsWorld::updateInBackground(float dt, uint32_t maxSteps)
{
    if (!stepThread_) {
        stepThread_ = std::make_unique<StepThread>([this] { runStep(results_, true); });
        if (stepThread_->ready.load() < 0) {
            FX_WARN("physics: no thread for steps in the background");
            return;
        }
        // (A step gives every core work: the frame's thread would lose its own for 5 to 10 ms at a time.)
        platform::raiseThreadPriority();
    }
    // (Steps that can't keep up slow time down. What they owe is dropped but for one: it could not be
    // caught up on, and would be run through in a hurry once they can.)
    accumulator_ = std::min({accumulator_ + dt, std::max(dt, kStep) + kStep, 0.25f});
    const uint64_t now = SDL_GetTicksNS(), before = std::exchange(updatedAt_, now);
    if (dt > 0.0f && before && now - before < 100'000'000) {  // (not over a pause)
        const float real = float(double(now - before) * 1e-9);
        realTime_ += (std::clamp(real / dt, 0.1f, 4.0f) - realTime_) * 0.2f;
    }
    sinceResults_ += dt;
    const float usual = std::min({dt, before_[0], before_[1]});  // a frame's length
    before_[1] = std::exchange(before_[0], dt);
#if defined(__EMSCRIPTEN__) && defined(BOX3D_GPU)
    // What the GPU answers comes while this thread is the browser's, else only between frames. And a step that is due is
    // waited for a little: it shares the GPU's one queue with the frames, which would run ahead of it, and time slow down.
    if (gpuMade_ && stepThread_->busy.load()) {
        const uint64_t until = now + (accumulator_ >= kStep ? 6'000'000 : 0);
        do
            gpuYield(std::max(float(int64_t(until - SDL_GetTicksNS())) * 1e-6f, 0.0f));
        while (stepThread_->busy.load() && SDL_GetTicksNS() < until);
    }
#endif
    for (uint32_t steps = 0; accumulator_ >= kStep && steps < maxSteps; ++steps) {
        // Not done: the frames go on, and time stands still until it is. Unless frames are long and steps
        // short (half of one): then several to a frame. One long frame is none of those: to wait for a
        // step in the next would make that one long as well, and so on.
        if (stepThread_->busy.load() && (steps == 0 || usual < kStep || stepMs_ > 500.0f * kStep)) {
            if (steps == 0 && std::exchange(paced_, false))  // (spread too far)
                paceMargin_ = std::min(paceMargin_ + 0.5f, 4.0f);
            break;
        }
        waitForStep();
        const double waited = waitedMs_.exchange(0.0);
        if (pending_)
            publish(results_, waited);
        accumulator_ -= kStep;
        // (On time, what is left over is how far the render is past this step; else a frame has passed
        // since about when it was done.)
        const bool late = accumulator_ >= kStep;
        const float apart = std::clamp(sinceResults_ - resultsLead_, kStep, 0.1f);
        resultsApart_ = late ? resultsApart_ + (apart - resultsApart_) * 0.125f : kStep;
        sinceResults_ = resultsLead_ = std::min(accumulator_, dt);
        stepBegin();
        if (water_ && water_->count())
            applyWater();
        // (What the scripts made, enabled or blew up since the last one: this step's thread sees to it first.)
        movers();
        kicksNow_ = kicksOf(blasts_);
        blasts_.clear();
        wakingNow_.swap(waking_);  // (empty: waitForStep)
        ++launch_;
        pending_ = true;
        pace(usual);
        stepThread_->launch();
    }
    alpha_ = std::min(sinceResults_ / resultsApart_, 1.0f);
    if (alpha_ < 1.0f) {
        writeEntityBodies(alpha_);
        renderPosed_ = true;
    }
}

void PhysicsWorld::update(float dt, bool fixedStep, uint32_t maxSteps)
{
    ++updates_;
    if (!b3World_IsValid(world_))
        return;
    impacts_.clear();  // (this update's steps': motions and stirs stay as of the last step)
    triggers_.clear();
    waterEntries_.clear();
    if (!fixedStep && gpuLater_ >= 0)
        useGpuWhenBig();
    if (!fixedStep && background_ && behind_ && kept_.empty() && (!stepThread_ || stepThread_->ready.load() > 0)) {
        updateInBackground(dt, maxSteps);
        return;
    }
    settle();
    if (pending_)  // (the last one in the background)
        publish(results_, 0.0);
    const uint64_t stepsBefore = stepIndex_;
    if (fixedStep) {
        if (maxSteps > 0)
            step();
        alpha_ = 1.0f;
    } else {
        accumulator_ = std::min(accumulator_ + dt, 0.25f);  // drop time after hitches instead of spiralling
        for (uint32_t steps = 0; accumulator_ >= kStep && steps < maxSteps; ++steps) {
            step();
            accumulator_ -= kStep;
        }
        alpha_ = accumulator_ / kStep;
    }
    if (stepIndex_ != stepsBefore) {
        const uint64_t t0 = SDL_GetTicksNS();
        motions_.clear();
        ++motionsRevision_;
        collectMotions(motions_);
        const double ms = double(SDL_GetTicksNS() - t0) * 1e-6;
        stepMs_ += float(ms);
        mainMs_ += float(ms);
        totalMs_ += ms;
    }
    if (alpha_ < 1.0f) {  // (the render's pose between the last two steps, until the next step)
        writeEntityBodies(alpha_);
        renderPosed_ = true;
    }
}

fpak::InstanceGpu PhysicsWorld::row(const Body& b, const b3Transform& t) const
{
    const b3Matrix3 m = b3MakeMatrixFromQuat(t.q);
    const float3 cols[3] = {f3(m.cx) * b.scale.x, f3(m.cy) * b.scale.y, f3(m.cz) * b.scale.z};
    fpak::InstanceGpu r = {};
    for (int row = 0; row < 3; ++row) {
        r.world[row][0] = (&cols[0].x)[row];
        r.world[row][1] = (&cols[1].x)[row];
        r.world[row][2] = (&cols[2].x)[row];
    }
    r.world[0][3] = t.p.x;
    r.world[1][3] = t.p.y;
    r.world[2][3] = t.p.z;
    r.mesh = b.mesh != ~0u ? b.mesh : pools_[b.shape == Shape::Box ? 0 : 1].mesh;
    r.tint = b.tint;
    r.flags = (b.hidden ? fpak::kInstanceHidden : 0u) | b.material << fpak::kInstanceMaterialShift;
    return r;
}

void PhysicsWorld::extract(std::vector<InstanceUpdate>& rows)
{
    FX_ZONE_CAT("PhysicsWorld::extract", Physics);
    rows.insert(rows.end(), left_.begin(), left_.end());  // (first: where they were, then anything since)
    left_.clear();
    for (uint32_t index : removed_) {
        const Body& b = bodies_[index];
        fpak::InstanceGpu hidden = row(b, b.curr);
        hidden.flags = fpak::kInstanceHidden;
        rows.push_back({b.slot, hidden});
    }
    removed_.clear();
    size_t keep = 0;
    for (uint32_t index : active_) {
        Body& b = bodies_[index];
        if (!b.live || b.posed) {
            b.active = false;
            continue;
        }
        b3Transform t = b.curr;
        if (alpha_ < 1.0f) {
            t.p = b3Lerp(b.prev.p, b.curr.p, alpha_);
            t.q = b3NLerp(b.prev.q, b.curr.q, alpha_);
        }
        // Same pose as last extracted (at rest, or physics paused/frozen): nothing to stream.
        if (!b.fresh && std::memcmp(&t, &b.extracted, sizeof(t)) == 0) {
            b.active = false;
            continue;
        }
        b.fresh = false;
        b.extracted = t;
        rows.push_back({b.slot, row(b, t)});
        active_[keep++] = index;
    }
    active_.resize(keep);
}

PhysicsStats PhysicsWorld::stats() const
{
    PhysicsStats s = {};
    // (of the step before, while one runs)
    const Counts c = stepThread_ && stepThread_->busy.load() ? counts_ : countsNow();
    s.bodies = liveBodies_;
    s.awake = c.awake;
    s.staticShapes = staticShapes_;
    for (const auto& [cell, bodies] : scatterCells_)
        s.staticShapes += uint32_t(bodies.size());
    s.steps = uint32_t(stepIndex_);
    s.entityBodies = uint32_t(entityBodies_.size());
    s.stepMs = stepMs_;
    s.totalMs = totalMs_;
    s.mainMs = mainMs_;
    s.contacts = c.contacts;
    s.gpuContacts = c.gpuContacts;
    s.gpuMs = c.gpuMs;
    s.gpuWaitMs = c.gpuWaitMs;
    return s;
}

b3Profile PhysicsWorld::profile() const
{
    return stepThread_ && stepThread_->busy.load() ? counts_.profile : valid() ? b3World_GetProfile(world_) : b3Profile{};
}

}  // namespace fx
