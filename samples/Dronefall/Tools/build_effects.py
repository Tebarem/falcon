"""Dronefall's effect textures, materials, particle prefabs and sound definitions, written from the
tables below (python Tools/build_effects.py, from the project's folder). Needs Pillow and numpy.

  Assets/Effects/{glow,smoke,scorch}.png and their .fmat   sprites and the scorch decal
  Assets/Effects/*.fprefab                                 particle effects (Scripts/Effects.cs emits them)
  Assets/Audio/*.fsound                                    what plays, from the clips in Assets/Audio/Clips
"""
import json
import os

import numpy as np
from PIL import Image

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EFFECTS = os.path.join(HERE, "Assets", "Effects")
AUDIO = os.path.join(HERE, "Assets", "Audio")


def write_json(path, value):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(value, f, indent=2)
        f.write("\n")


# ---- Textures ----
def grid(n):
    a = (np.arange(n) + 0.5) / n * 2.0 - 1.0
    return np.meshgrid(a, a)


def noise(n, cells, rng):
    """Smooth value noise, n x n, in 0..1."""
    small = rng.random((cells + 1, cells + 1)).astype(np.float32)
    img = Image.fromarray((small * 255).astype(np.uint8)).resize((n, n), Image.BICUBIC)
    return np.asarray(img, dtype=np.float32) / 255.0


def save(name, rgb, alpha):
    n = alpha.shape[0]
    out = np.zeros((n, n, 4), dtype=np.uint8)
    out[..., :3] = np.clip(rgb, 0, 1)[..., None] * 255 if rgb.ndim == 2 else np.clip(rgb, 0, 1) * 255
    out[..., 3] = np.clip(alpha, 0, 1) * 255
    Image.fromarray(out, "RGBA").save(os.path.join(EFFECTS, name))


def textures():
    rng = np.random.default_rng(7)
    # A soft dot: bright in the middle, gone at the edge.
    x, y = grid(128)
    r = np.sqrt(x * x + y * y)
    save("glow.png", np.ones_like(r), np.clip(1.0 - r, 0, 1) ** 2.2)
    # A puff: a soft disc eaten by noise (never solid: smoke is seen through).
    puff = np.clip(1.0 - r, 0, 1) ** 1.6 * (0.35 + 0.65 * noise(128, 5, rng)) * (0.55 + 0.45 * noise(128, 11, rng))
    save("smoke.png", np.ones_like(r), puff / puff.max() * 0.9)
    # A scorch: soot, thick in the middle with an uneven edge, thinning to nothing.
    x, y = grid(256)
    r = np.sqrt(x * x + y * y)
    edge = 0.42 + 0.22 * noise(256, 5, rng) + 0.1 * (noise(256, 12, rng) - 0.5)
    core = np.clip((edge - r) / 0.22, 0, 1)
    core = core * core * (3 - 2 * core)
    halo = np.clip(1.0 - r / 0.96, 0, 1) ** 2.2
    alpha = np.clip(0.8 * core * (0.75 + 0.35 * noise(256, 24, rng)) + 0.45 * halo, 0, 0.9)
    save("scorch.png", 0.03 + 0.04 * noise(256, 14, rng), alpha)
    for name, rough in (("Glow", 1.0), ("Smoke", 1.0), ("Scorch", 0.95)):
        write_json(os.path.join(EFFECTS, name + ".fmat"), {
            "format": 1, "name": name, "baseColor": [1, 1, 1, 1], "metallic": 0, "roughness": rough,
            "alpha": "blend", "textures": {"baseColor": f"Assets/Effects/{name.lower()}.png"}})


# ---- Particle effects ----
def between(a, b):
    return {"mode": "range", "a": a, "b": b}


def over_life(*keys):
    return {"mode": "curve", "curveA": [list(k) for k in keys]}


def fade(colors, alphas):
    return {"mode": "gradient", "gradientA": {"colors": [list(c) for c in colors], "alphas": [list(a) for a in alphas]}}


# None of them emits by itself (rate 0, looping so it is never "done"): Scripts/Effects.cs asks
# for a burst and puts its particles where the thing happened.
QUIET = {"loop": True, "burst": 0, "rate": 0}
GLOW = {"material": "Assets/Effects/Glow.fmat", "blend": "additive"}

EFFECT_PREFABS = {
    # Hot bits thrown out of a hit or a wreck, falling.
    "Sparks": {
        "particleEffect": {
            "maxParticles": 1500, "lifetime": between(0.25, 0.6), "damping": 2.5,
            "color": True, "brightness": 7,
            "gradient": fade([(0, 1, 0.85, 0.5), (0.5, 1, 0.45, 0.1), (1, 0.6, 0.1, 0.02)], [(0, 1), (0.7, 1), (1, 0)]),
            "size": True, "initialScale": between(0.1, 0.22), "scale": over_life((0, 1), (1, 0.25)),
            "force": True, "forceDirection": [0, -9.81, 0], "forceScale": 0.7},
        "particleSphereEmitter": {**QUIET, "radius": 0.25, "velocity": between(3, 10)},
        "particleSprite": {**GLOW, "alignment": "velocity", "stretch": 0.05}},
    # The blast itself: one bright ball, gone in a moment, that lights what is round it.
    "Flash": {
        "particleEffect": {
            "maxParticles": 64, "lifetime": between(0.13, 0.18),
            "color": True, "brightness": 9,
            "gradient": fade([(0, 1, 0.9, 0.7), (0.4, 1, 0.55, 0.15), (1, 0.8, 0.2, 0.05)], [(0, 1), (0.5, 0.8), (1, 0)]),
            "size": True, "initialScale": between(1.8, 2.4), "scale": over_life((0, 0.4), (0.3, 1), (1, 0.7))},
        "particleSphereEmitter": {**QUIET, "radius": 0.05, "velocity": 0},
        "particleSprite": dict(GLOW),
        "particleLight": {"lightColor": [1, 0.55, 0.2, 1], "intensity": over_life((0, 90), (1, 0)), "range": 8, "maxLights": 6}},
    # What is left hanging over a wreck.
    "Smoke": {
        "particleEffect": {
            "maxParticles": 400, "lifetime": between(0.7, 1.3), "randomVelocity": 0.9, "damping": 1.5,
            "rotation": True, "initialRoll": between(0, 360), "roll": between(-40, 40),
            "color": True, "gradient": fade([(0, 0.3, 0.2, 0.14), (0.25, 0.16, 0.15, 0.15), (1, 0.1, 0.1, 0.11)], [(0, 0), (0.15, 0.6), (1, 0)]),
            "size": True, "initialScale": between(0.8, 1.3), "scale": over_life((0, 0.5), (1, 1.9)),
            "force": True, "forceDirection": [0, 1.6, 0]},
        "particleSphereEmitter": {**QUIET, "radius": 0.35, "velocity": between(0.2, 0.8)},
        "particleSprite": {"material": "Assets/Effects/Smoke.fmat", "blend": "alpha", "lit": True, "depthFeather": 0.3}},
    # A shard taken, a level gained: green motes going up.
    "Glint": {
        "particleEffect": {
            "maxParticles": 600, "lifetime": between(0.3, 0.6), "damping": 3,
            "color": True, "brightness": 6, "gradient": fade([(0, 0.8, 1, 0.5), (1, 0.4, 1, 0.15)], [(0, 1), (0.6, 1), (1, 0)]),
            "size": True, "initialScale": between(0.07, 0.15), "scale": over_life((0, 1), (1, 0.2)),
            "force": True, "forceDirection": [0, 2.5, 0]},
        "particleSphereEmitter": {**QUIET, "radius": 0.3, "velocity": between(1, 3.5)},
        "particleSprite": dict(GLOW)},
    # The player's own light: a bolt leaving, lightning landing.
    "Zap": {
        "particleEffect": {
            "maxParticles": 400, "lifetime": between(0.12, 0.28), "damping": 4,
            "color": True, "brightness": 7, "gradient": fade([(0, 0.75, 0.97, 1), (1, 0.15, 0.6, 1)], [(0, 1), (0.5, 1), (1, 0)]),
            "size": True, "initialScale": between(0.08, 0.18), "scale": over_life((0, 1), (1, 0.2))},
        "particleSphereEmitter": {**QUIET, "radius": 0.12, "velocity": between(1.5, 6)},
        "particleSprite": {**GLOW, "alignment": "velocity", "stretch": 0.04}},
}


def effects():
    for name, parts in EFFECT_PREFABS.items():
        write_json(os.path.join(EFFECTS, name + ".fprefab"),
                   {"format": 1, "name": name, "entities": [{"id": "0", "name": name, "kind": "empty", **parts}]})


# ---- Sounds ----
def clips(stem, *numbers):
    return [f"Assets/Audio/Clips/{stem}_{n:03d}.ogg" for n in numbers]


# In the world (heard from where it happened, no echo traced: there can be dozens a second).
def world(volume, near, far, at_once, cooldown):
    return {"volume": volume, "volumeRandom": 1.5, "pitchRandom": 1.5, "selection": "shuffle", "spatial": True,
            "minDistance": near, "maxDistance": far, "occlusion": False, "transmission": False, "reflections": False,
            "bus": "sfx", "maxInstances": at_once, "cooldown": cooldown}


# The player's own (not placed).
def own(volume, at_once, cooldown, bus="sfx", pitch_random=1.0):
    return {"volume": volume, "volumeRandom": 1, "pitchRandom": pitch_random, "selection": "shuffle", "spatial": False,
            "bus": bus, "maxInstances": at_once, "cooldown": cooldown}


SOUNDS = {
    "DroneDown": (clips("explosionCrunch", 0, 1, 2, 3, 4), world(-7, 5, 70, 5, 60)),
    "BruteDown": (clips("lowFrequency_explosion", 0, 1), world(-2, 8, 90, 2, 120)),
    "Hit": (clips("impactMetal_light", 0, 1, 2, 3), world(-12, 3, 40, 4, 70)),
    "SawCut": (clips("impactMetal", 0, 1, 2, 3, 4), world(-15, 3, 30, 3, 110)),
    "Spit": (clips("laserRetro", 0, 1, 2), {**world(-11, 4, 50, 3, 90), "pitch": -5}),
    "Bolt": (clips("laserSmall", 0, 1, 2, 3, 4), own(-15, 3, 50, pitch_random=1.5)),
    "Arc": (clips("laserLarge", 0, 1, 2), {**own(-11, 2, 150), "pitch": 4}),
    "Pulse": (clips("forceField", 0, 1), own(-8, 2, 200)),
    "Dash": (clips("thrusterFire", 0, 1), own(-9, 2, 150)),
    "Hurt": (clips("impactPunch_heavy", 0, 1, 2), own(-4, 2, 120)),
    "Pickup": (clips("glass", 1, 2, 3, 4), own(-19, 3, 45, pitch_random=2.5)),
    "LevelUp": (clips("confirmation", 2), own(-6, 1, 200, bus="ui", pitch_random=0)),
    "Pick": (clips("select", 1, 2), own(-6, 2, 60, bus="ui", pitch_random=0.3)),
    "Start": (clips("confirmation", 1), own(-6, 1, 200, bus="ui", pitch_random=0)),
    "Pause": (clips("open", 1), own(-8, 1, 80, bus="ui", pitch_random=0)),
    "Resume": (clips("close", 1), own(-8, 1, 80, bus="ui", pitch_random=0)),
    "Down": (clips("error", 4), {**own(-4, 1, 500, bus="ui", pitch_random=0), "pitch": -4}),
    "Won": (clips("confirmation", 3), own(-3, 1, 500, bus="ui", pitch_random=0)),
    "Alarm": (clips("error", 4), {**own(-5, 1, 1000, bus="ui", pitch_random=0), "pitch": -9}),
    "Hum": (clips("spaceEngineLow", 0), {"volume": -24, "loop": True, "spatial": False, "bus": "ambience", "vary": False}),
    "Music": (["Assets/Audio/Music/loop.ogg"], {"volume": -11, "loop": True, "spatial": False, "bus": "music", "vary": False}),
}


def sounds():
    for name, (files, fields) in SOUNDS.items():
        for path in files:
            if not os.path.exists(os.path.join(HERE, path)):
                raise SystemExit(f"{name}: no clip {path}")
        write_json(os.path.join(AUDIO, name + ".fsound"), {"format": 1, "name": name, "clips": files, **fields})


if __name__ == "__main__":
    os.makedirs(EFFECTS, exist_ok=True)
    textures()
    effects()
    sounds()
    print(f"effects: 3 textures, {len(EFFECT_PREFABS)} particle effects, {len(SOUNDS)} sounds")
