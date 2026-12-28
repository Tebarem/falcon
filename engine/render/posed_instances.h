#pragma once
// Instances posed on the GPU: physics hands over its moving bodies' poses once a step (the last two of
// each), and every frame a compute pass (pose_instances.slang) writes the instance table's rows in between
// them. A frame then costs the CPU the same for ten bodies or forty thousand: no rows made, compared and
// uploaded, no shadow bounds, no ray tracing refit on the CPU (SceneBvh::setPosed).
//
// Only the nearest of them cast shadows (setCasters): each caster's shadow is drawn again every frame it
// moves, over every page it touches, and that for all of a crowd is most of a frame.
//
// An instance leaves by an ordinary row (InstanceUpdate) of where it is now: at rest, hidden, or put
// elsewhere. Until then the renderer's own copy of the table does not have its transform.

#include "assets/fpak_format.h"
#include "core/math.h"

#include <SDL3/SDL_gpu.h>

#include <cstdint>
#include <vector>

namespace fx {

class GpuDevice;
class ScenePak;
class VirtualShadowMap;

// (mirrored in pose_instances.slang)
struct PosedInstance {
    float from[3];
    uint32_t slot;          // kNoSlot: gone since the step
    float to[3];
    uint32_t fromTurn[2];   // quaternions, x y z w in 16 bits each
    uint32_t toTurn[2];
    float scale[3];
    uint32_t casts;         // (the renderer's: one of the nearest, see setCasters)
    uint32_t pad;
};
static_assert(sizeof(PosedInstance) == 64);

void packTurn(const float q[4], uint32_t out[2]);
// The later of its poses as a row's transform.
void posedTransform(const PosedInstance& p, float world[3][4]);

struct PosedStep {
    static constexpr uint32_t kNoSlot = 0xffffffffu;
    std::vector<PosedInstance> items;
    float bounds[6] = {0, 0, 0, 0, 0, 0};    // round all of them (min, max)
    uint64_t revision = 0;                   // another step, another number
};

class PosedInstances {
public:
    bool init(const GpuDevice& gpu, const ScenePak& pak);
    void shutdown();
    // The poses from now on (null: none), and how far between the two of each this frame is (0 .. 1).
    void set(const PosedStep* step, float alpha) { step_ = step, alpha_ = alpha; }
    const PosedStep* step() const { return step_; }
    // How many cast shadows, the nearest to `eye`: chosen again with each step, and when the eye moved.
    // After set(), before moved().
    void setCasters(uint32_t most, float3 eye);
    uint32_t count() const { return step_ ? uint32_t(step_->items.size()) : 0; }
    // After the frame's own rows are up, before anything reads the table: the poses written into it, last
    // frame's kept in `previous`, and the shadow pages they were and are over given to the shadow map.
    void record(SDL_GPUCommandBuffer* cmd, SDL_GPUBuffer* previous, VirtualShadowMap& vsm);
    // Whether this frame shows them elsewhere than the last (not when paused), after set().
    bool moved() const { return step_ && (step_->revision != drawnRevision_ || alpha_ != drawnAlpha_ || chosen_ != uploadedChoice_); }

private:
    bool reserve(uint32_t count);

    SDL_GPUDevice* device_ = nullptr;
    const ScenePak* pak_ = nullptr;
    SDL_GPUComputePipeline* pass_ = nullptr;
    SDL_GPUBuffer* poses_ = nullptr;
    SDL_GPUBuffer* spheres_ = nullptr;
    SDL_GPUTransferBuffer* upload_ = nullptr;
    uint32_t capacity_ = 0;
    const PosedStep* step_ = nullptr;
    float alpha_ = 1.0f;
    uint64_t uploaded_ = 0;      // the revision in poses_
    uint64_t drawnRevision_ = 0;  // what the last frame showed, and for how many frames
    float drawnAlpha_ = -1.0f;
    uint32_t drawnFor_ = 0;
    std::vector<uint8_t> casting_;   // per slot: it casts one
    std::vector<uint32_t> casters_;  // those slots
    std::vector<float> distances_, sorted_;  // (setCasters' own)
    std::vector<std::vector<uint32_t>> near_;
    float limit_ = 3.4e38f;  // the pool's edge, last time (squared)
    float3 chosenFrom_ = {};
    uint64_t chosenRevision_ = 0, chosen_ = 0, uploadedChoice_ = 0;  // for which step, how many choices so far, the one in poses_
};

}  // namespace fx
