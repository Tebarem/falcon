#pragma once

// Physics sounds: what Box3D's contacts sound like, from each surface's sounds (or synthesized;
// assets/surface_sound.h), placed where they happen (so they are occluded, echo and reverberate as
// any sound in the world).
//
// Those that sound alike and are close together are one sound: a building coming down is thousands
// of hits a second, and as many voices would neither fit nor be told apart. A group is a surface's
// sounds within a few metres (more, farther from the listener: about 11 degrees of its view), at
// the middle of what is in it, as loud as all of it together (their powers added).
//   - Impacts: each hit of a step (its approach speed) sounds on both surfaces, louder for faster
//     and heavier hits, lower for heavier things, each damped by how soft the other one is (metal
//     on sand: mostly a thud). A group's hits of 60 ms are one impact. One of many hits plays only
//     the loudest now and then; the rest are its rubble, a loop made of many of the surface's
//     impacts, as loud as they come fast and hard. None beyond 60 m, for loud groups up to 240.
//   - Scrapes and rolls: what slides along a surface, or balls rolling on it, play a loop that
//     follows them (its level with the speed and how hard they press, its pitch with the speed),
//     fading out when they stop or part.
// At most 8 new impacts a frame, 10 loops of rubble and 8 of what slides or rolls, the loudest, and
// the loops together only so loud.

#include "assets/surface_sound.h"
#include "audio/audio_mixer.h"
#include "physics/physics_world.h"

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace fx {

class AudioSystem;
struct Rubble;

struct PhysicsAudioStats {
    uint64_t impacts = 0, scrapes = 0, rolls = 0;  // started since the start
    uint64_t hits = 0;                             // that the impacts and the rubble were made of
    uint32_t loops = 0;                            // scrapes and rolls playing now
    uint32_t rubble = 0;                           // and groups of many hits
};

class PhysicsAudio {
public:
    void update(const PhysicsWorld& physics, AudioSystem& audio, float3 listener, double time);
    void stopAll(AudioSystem& audio);
    const PhysicsAudioStats& stats() const { return stats_; }

private:
    // What a contact side sounds like: a surface (whose own gain and pitch are 1), and its own.
    struct Side {
        uint32_t surface = 0;
        float gain = 1.0f, pitch = 1.0f;
    };
    struct Loop {
        AudioVoice voice = 0;
        float level = 0.0f;
    };
    struct HitGroup {
        uint32_t surface = 0;
        float3 position;
        // This window's: powers (gain squared), the places and pitches by them, the pairs of the first few.
        float power = 0.0f, loudest = 0.0f, pitch = 0.0f;
        float3 middle = {0, 0, 0};
        float hits = 0.0f;
        uint64_t pairs[8] = {};
        float pairPower[8] = {};
        uint32_t pairCount = 0;
        bool quiet = true;  // nothing hit in the last window: the next is heard at once
        double begin = 0.0, end = 0.0, nextImpact = 0.0;
        // Over the windows: hits in one, the power a second its rubble has to have, and has.
        float density = 0.0f, wanted = 0.0f, now = 0.0f, rubblePitch = 1.0f;
        Loop loop;
    };
    struct MotionGroup {
        uint32_t surface = 0;
        bool roll = false;
        float3 position;
        float power = 0.0f, pitch = 0.0f;  // after the last step
        float3 middle = {0, 0, 0};
        uint32_t count = 0;
        float wanted = 0.0f, now = 0.0f, pitchNow = 1.0f;  // gain
        double seen = 0.0;
        Loop loop;
    };

    Side sideOf(const ContactSide& side, float3 point, AudioSystem& audio);
    void addHit(const Side& side, const PhysicsImpact& hit, float gain, float pitch, float count, float each, float distance,
                double time);
    void updateHits(const PhysicsWorld& physics, AudioSystem& audio, float3 listener, double time);
    void updateMotions(const PhysicsWorld& physics, AudioSystem& audio, float3 listener, double time);
    void updateLoops(AudioSystem& audio, float3 listener, float dt, double time);

    std::vector<SurfaceSound> surfaces_;
    std::vector<const Rubble*> rubble_;               // by surface (null: not made yet)
    std::unordered_map<uint64_t, Side> sides_;        // by AudioSystem::surfaceKey, for a second
    uint64_t motionsRevision_ = ~0ull;
    bool motionsWait_ = false;                        // the last frame left them for this one
    double sidesFrom_ = 0.0;
    std::vector<HitGroup> hits_;
    std::vector<MotionGroup> motions_;
    std::vector<AudioVoice> impacts_;                 // ringing (stopped with the game)
    double last_ = -1.0;
    uint64_t frame_ = 0;
    PhysicsAudioStats stats_;
};

}  // namespace fx
