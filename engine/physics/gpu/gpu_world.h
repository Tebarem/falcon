// Box3D's step on the GPU. What a program calls is here; what Box3D itself calls (patched in:
// cmake/patches/box3d-gpu.patch) is in gpu_hooks.h.
//
// While a world steps on the GPU, the contacts of its spheres, capsules and hulls are there and only there:
// finding them, the narrow phase, coloring and solving are one trip a step. The bodies stay there as well: what
// asks for one (or for all, as b3World_GetBodyEvents does) gets it from a copy, and what is changed goes up with
// the next step. Triangle meshes, height fields and compounds are still collided by the CPU (and solved on the
// GPU), as is continuous collision; sensors, ray casts and overlaps are as ever.
//
// What is different on the GPU:
// - results are not the same bit for bit as the CPU's, nor from one GPU to another: not for lockstep or
//   rollback;
// - hit events have no contact id;
// - b3Body_GetContactData and b3Shape_GetContactData bring all contacts back to the CPU, and the world steps
//   there for the next five seconds;
// - bodies fall asleep only once nearly all of them are at rest, and half of them or more in islands (what
//   touches) in which all are: the CPU then takes the world back for a moment and puts those to sleep.
// Worlds with awake joints, moving meshes, shapes that want begin and end touch events, pre-solve, filter or
// mixing callbacks, or a recording step on the CPU.
#pragma once

#include "box3d/id.h"
#include "box3d/math_functions.h"
#include "box3d/types.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct b3GpuStats
{
    bool enabled;
    bool active;       // the last step ran on the GPU
    char device[128];
    int gpuContacts;   // that the GPU found
    int cpuContacts;   // touching ones that the CPU found, solved on the GPU
    int solved;        // of the GPU's, those touching
    int recycled;      // and those that kept their manifold
    int added;         // new ones
    int fast;          // bodies that moved so far that they may have passed through something
    int swept;         // and those that would have
    int frozen;        // bodies that lie still among others that do: left alone until something moves them
    int finished;      // bodies whose step the CPU finished: those with a mesh or the like, or near one
    int colors;
    int overflow;      // solved one after the other
    // Milliseconds of the last step:
    float pack, submit, wait;    // the CPU's
    float idle;                  // of the wait, between the parts of a paced step (b3World_SetGpuPace)
    int markCount;               // the GPU's, by pass
    const char* markNames[32];
    float markMs[32];
} b3GpuStats;

// From the next step on, steps with at least minContacts awake contacts run on the GPU. (The trip there and
// back costs some tenths of a millisecond: small scenes are faster on the CPU.) False when there is no GPU
// for it, with why in error.
bool b3World_EnableGpu(b3WorldId worldId, int minContacts, char* error, int errorCapacity);
void b3World_DisableGpu(b3WorldId worldId);
// The slow part of it, on any thread: what the GPU needs before a world uses it. Null: no GPU for it.
struct GpuDevice* b3CreateGpuDevice(char* error, int errorCapacity);
void b3DestroyGpuDevice(struct GpuDevice* device);
// b3World_EnableGpu with one made before, which the world then has. (Destroys it if it has one already.)
bool b3World_EnableGpuWith(b3WorldId worldId, int minContacts, struct GpuDevice* device);
b3GpuStats b3World_GetGpuStats(b3WorldId worldId);

// A body as a step on the GPU left it.
typedef struct b3GpuPose
{
    b3Quat q;
    b3Vec3 p;
    uint32_t step;
    b3Vec3 v;
    float sleepTime;
    b3Vec3 w;
    uint32_t flags;
} b3GpuPose;
#define B3_GPU_POSE_IS_NEWS ( 1u << 26 )  // (of its flags: the CPU finished it, the GPU doesn't have it yet)
typedef struct b3GpuPoses
{
    // By b3BodyId.index1 - 1, for bodies that were awake: last[i].step is step then, before[i].step the one before.
    const b3GpuPose* last;
    const b3GpuPose* before;
    uint32_t step;
    int count;
} b3GpuPoses;
// All bodies at once, as the last step and the one before left them: without what was changed since, and good until
// the world steps. Empty when the last step ran on the CPU.
b3GpuPoses b3World_GetGpuPoses(b3WorldId worldId);
// The GPU's own copy of `last`, as the renderer's buffer (gpuShare), but for those that are news. Null when it has none.
void* b3World_ShareGpuPoses(b3WorldId worldId);

// A touching contact whose surfaces pass each other, or that has a ball rolling.
typedef struct b3GpuMotion
{
    b3ShapeId shapeIdA, shapeIdB;
    b3Vec3 point;
    b3Vec3 normal;
    float slip;     // m/s
    float impulse;  // of the last substep
} b3GpuMotion;

// The GPU's work of the next step doesn't run at once, which holds up whatever else it draws just then, but in parts
// spread over so many ms from now; its results are there then (0: as fast as it goes, as at first).
void b3World_SetGpuPace(b3WorldId worldId, float ms);
// Someone waits for the step: what is left of it runs at once. From any thread, also while it is under way.
void b3World_HurryGpu(b3WorldId worldId);

// Up to a thousand of them come back with every step on the GPU: those faster than minSpeed, or than what
// leaves so few. (Of contacts of shapes with hit events. 0: none, as at first.)
void b3World_SetGpuMotionSpeed(b3WorldId worldId, float minSpeed);
// The last step's: how many. None when it ran on the CPU.
int b3World_GetGpuMotions(b3WorldId worldId, b3GpuMotion* motions, int capacity);

// The hits of a step on the GPU are contact events like others, which takes a moment for thousands. Kept apart they
// are not among those: here they are, to be asked for by several threads until the next step. (false: its shapes are
// gone)
void b3World_KeepGpuHits(b3WorldId worldId, bool apart);
int b3World_GetGpuHitCount(b3WorldId worldId);
bool b3World_GetGpuHit(b3WorldId worldId, int index, b3ContactHitEvent* event);

// Called as a step begins to wait for the GPU (true) and is done waiting, on the thread that waits: a profiler can
// tell that from work.
void b3SetGpuWaitCallback(void (*callback)(bool begin));

// Cross-GPU bit-exact self-test for det_math.slang (4,096 deterministic edge cases reduced to a 64-bit hash).
uint64_t b3GpuRunDetMathTest(struct GpuDevice* device);

// O(1) check whether the GPU currently holds valid poses without triggering readback.
bool b3World_HasGpuPoses(b3WorldId worldId);
// Read-only body kinematics getter that avoids B3_GPU_SYNC_BODY / B3_GPU_USE_BODY side effects.
typedef struct b3GpuBodyMotion
{
    b3WorldTransform transform;
    b3Pos center;
    b3Vec3 linearVelocity;
    b3Vec3 angularVelocity;
    float mass;
    float gravityScale;
    bool awake;
} b3GpuBodyMotion;
bool b3World_GetBodyMotion(b3WorldId worldId, b3BodyId bodyId, b3GpuBodyMotion* out);
// Deterministic 64-bit canonical world state hash computed directly on the GPU.
uint64_t b3World_GetGpuStateHash(b3WorldId worldId);

// VRAM-to-VRAM rollback snapshot for deterministic GPU physics.
struct b3World;
typedef struct b3GpuSnapshot b3GpuSnapshot;
bool b3GpuCaptureSnapshot(struct b3World* world, b3GpuSnapshot** slot);
bool b3GpuSnapshotIsActive(const b3GpuSnapshot* snap);
bool b3GpuRestoreSnapshot(struct b3World* world, const b3GpuSnapshot* snap);
void b3GpuDestroySnapshot(struct b3World* world, b3GpuSnapshot* snap);

#ifdef __cplusplus
}
#endif
