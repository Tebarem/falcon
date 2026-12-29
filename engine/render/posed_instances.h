#pragma once
// Instances posed on the GPU: physics hands over its moving bodies' poses once a step (the last two of
// each), and every frame a compute pass (pose_instances.slang) writes the instance table's rows in between
// them. A frame then costs the CPU the same for ten bodies or forty thousand: no rows made, compared and
// uploaded, no shadow bounds, no ray tracing refit on the CPU (SceneBvh::setPosed).
//
// The poses stay on the GPU where physics steps on the renderer's device (PosedStep::results): a step then sends up
// only those that began or ended moving, or that the CPU finished. Else, and after a step no frame showed, all go up.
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
    uint32_t body;          // its pose in PosedStep::results
};
static_assert(sizeof(PosedInstance) == 64);

void packTurn(const float q[4], uint32_t out[2]);
// The later of its poses as a row's transform.
void posedTransform(const PosedInstance& p, float world[3][4]);

struct PosedStep {
    static constexpr uint32_t kNoSlot = 0xffffffffu;
    std::vector<PosedInstance> items;
    float bounds[6] = {0, 0, 0, 0, 0, 0};    // round all of them (min, max)
    uint64_t revision = 0;                   // another step, or one gone since: another number
    uint64_t step = 0;                       // counts the steps
    // Physics' own buffer of poses, when it is on the renderer's device (null: it isn't), and the items it is not
    // enough for: all others were there after the step before, and are now where it says.
    SDL_GPUBuffer* results = nullptr;
    std::vector<uint32_t> changed;
};

class PosedInstances {
public:
    bool init(const GpuDevice& gpu, const ScenePak& pak);
    void shutdown();
    // The poses from now on (null: none), and how far between the two of each this frame is (0 .. 1).
    void set(const PosedStep* step, float alpha)
    {
        step_ = step, alpha_ = alpha;
        if (!step)
            taken_ = 0;
    }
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
    bool upload(SDL_GPUCommandBuffer* cmd);
    void gather(uint32_t from);
    bool casts(const PosedInstance& p) const { return p.slot < casting_.size() && casting_[p.slot]; }

    SDL_GPUDevice* device_ = nullptr;
    const ScenePak* pak_ = nullptr;
    SDL_GPUComputePipeline* pass_ = nullptr;
    SDL_GPUComputePipeline *advance_ = nullptr, *patch_ = nullptr;
    SDL_GPUBuffer* poses_ = nullptr;
    SDL_GPUBuffer* patches_ = nullptr;
    SDL_GPUBuffer* spheres_ = nullptr;
    SDL_GPUTransferBuffer* upload_ = nullptr;
    uint32_t capacity_ = 0;
    const PosedStep* step_ = nullptr;
    float alpha_ = 1.0f;
    uint64_t uploaded_ = 0;      // the revision in poses_
    uint64_t taken_ = 0;         // the step in poses_ (0: none)
    size_t changedSeen_ = 0;     // of that step's
    std::vector<uint8_t> uploadedCasts_;             // per item
    std::vector<std::vector<uint32_t>> stale_;       // the items to go up one by one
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
