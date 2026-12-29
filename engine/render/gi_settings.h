#pragma once

// Global illumination's settings (render/probe_gi.h: irradiance probes lit by rays through the
// scene's BVH), the editor's Lighting panel.

#include <cstdint>

namespace fx {

struct GiSettings {
    bool enabled = true;
    float intensity = 1.0f;     // bounced light
    float skyIntensity = 1.0f;  // sky light where the probes' rays get out
    uint32_t sceneRevision = 0; // bump to relight everything (a new scene, a committed edit)
    // Bump to relight only `region` (world min xyz, max xyz) first: what an editor drag moved.
    uint32_t regionRevision = 0;
    float region[6] = {};
    float probeSpacing = 1.0f;    // the finest probe grid's spacing (metres)
    uint32_t probeRays = 262144;  // rays a frame at 60 frames a second (fewer a frame above that)
    // The time this frame's rays stand for. A sixtieth: a whole frame's rays (captures, test
    // scripts: the same frames whatever the clock says). Less: that share of them for the probes
    // only averaging their noise away, so the probes cost a second what they do at 60 frames a
    // second however many frames it has (at 400 they took half the frame). New and changed
    // probes may take twice that share.
    float frameSeconds = 1.0f / 60.0f;
    // GPU milliseconds a frame the probe updates may take (0: no limit), learnt from what they
    // took a probe in recent frames. Near a mountain each ray crosses many tall terrain patches
    // and the same probes cost five times what they do over flat ground (9 ms a frame running at
    // one). Off where the frames must come out the same (captures, test scripts).
    float gpuBudgetMs = 0.0f;
    // No probe updates this frame; what it would have had goes to the next ones.
    bool hold = false;
    // All the updates the probes still want in as few frames as they fit, however long those take: for a test or a
    // capture that waits for the light to settle (some 480 frames at the usual pace).
    bool settle = false;
    // The BVH's top level rebuilt on a job thread (render/ray_tracing/scene_bvh.h), the probes
    // tracing the last one until it lands. Off where the frames must come out the same.
    bool asyncTopLevel = false;
};

}  // namespace fx
