"""Demolition's city: its parts and the pieces they break into, their materials, the scene, the effects and the sound
definitions (python Tools/build_scene.py; needs Pillow and numpy, takes a minute).

city/sheets.py draws the textures, city/kit.py makes the parts, city/shapes.py cuts them up, city/layout.py says what
stands where. The scripts get the pieces' places as Scripts/CityParts.cs.
"""
import json
import math
import os
import sys

import numpy as np
from PIL import Image

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.join(ROOT, "Tools", "city"))

import kit  # noqa: E402
import layout  # noqa: E402
import shapes  # noqa: E402
import sheets  # noqa: E402

CITY = os.path.join(ROOT, "Assets", "City")

def write_json(path, value):
    path = os.path.join(ROOT, path)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(value, f, indent=1)
        f.write("\n")


# ---- the parts and their pieces ----
def parts():
    made = kit.parts()
    models = {}
    lines = []
    total = triangles = 0
    for part in made:
        if part.sheet not in models:
            mask = part.sheet == "Leaves"
            textures = {"color": "Textures/Leaves_color.png"} if mask else {k: f"Textures/{part.sheet}_{k}.jpg" for k in ("color", "normal", "arm")}
            models[part.sheet] = shapes.Model(part.sheet, textures, mask)
        model = models[part.sheet]
        triangles += model.mesh(part.name, part.solids, whole=True)
        rng = np.random.default_rng(sum(map(ord, part.name)))
        cuts = []
        tags = {}
        for solid in part.solids:
            tags.setdefault(solid.tag, []).append(solid)
        for tag, solids in tags.items():
            size = part.size.get(tag) or kit.SIZES["wheel" if tag.startswith("wheel") else tag]
            for cut in shapes.shatter(solids, size, part.look, rng, 0.6 if tag == "glass" else 0.0 if tag.startswith("wheel") else 0.35):
                lo, hi = shapes.bounds(cut)
                if (hi - lo).max() < 0.12:
                    continue
                center, half = (lo + hi) / 2, np.maximum((hi - lo) / 2 * 0.95 - 0.004, 0.02)
                cuts.append((float(np.prod(half)), len(cuts), tag, cut, lo, hi, center, half))
        pieces = []  # (the largest first: where there is no room for all, these)
        for _, _, tag, cut, lo, hi, center, half in sorted(cuts, key=lambda c: (-c[0], c[1])):
            model.mesh(f"{part.name}.{len(pieces)}", cut + rebar(part, tag, cut, lo, hi, rng), center)
            kind = {"mass": "m", "glass": "g", "leaf": "l"}.get(tag, "o")
            pieces.append(kind + ",".join(f"{v:.3f}" for v in (*center, *half)))
        if part.box:
            lo, hi = np.array(part.box[0]), np.array(part.box[1])
            model.mesh(f"{part.name}.all", part.solids, (lo + hi) / 2, whole=True)
        total += len(pieces)
        lo, hi = part.box or ((0, 0, 0), (0, 0, 0))
        lines.append(f"{part.name}|{part.kind}|{int(part.whole)}|{','.join(f'{v:.3f}' for v in (*lo, *hi))}|{';'.join(pieces)}")
    os.makedirs(CITY, exist_ok=True)
    for name, model in models.items():
        model.save(os.path.join(CITY, name + ".gltf"))
    with open(os.path.join(ROOT, "Scripts", "CityParts.cs"), "w", encoding="utf-8", newline="\n") as f:
        f.write("namespace Demolition;\n\n/// <summary>Written by Tools/build_scene.py: each part's name, kind, whether it can be thrown whole, its box, and\n"
                "/// its pieces (what they are, centre, half extents; the largest first; the mesh of piece 3 of Road is Road.3, that of the whole of it Road.all).</summary>\n"
                "internal static class CityParts\n{\n    public const string All = \"\"\"\n" + "".join(f"        {line}\n" for line in lines) + "        \"\"\";\n}\n")
    print(f"{len(made)} parts ({triangles} triangles), {total} pieces")
    return {p.name: p for p in made}


def rebar(part, tag, cut, lo, hi, rng):
    """Steel that sticks out of broken concrete."""
    if tag != "mass" or part.kind not in ("slab", "column") or (hi - lo).max() < 0.5:
        return []
    m = shapes.Maker(part.look.regions)
    long = int(np.argmax(hi - lo))
    for _ in range(int(rng.integers(1, 4))):
        a = lo + (hi - lo) * rng.uniform(0.25, 0.75, 3)
        side = int(rng.integers(2))
        a[long] = (lo, hi)[side][long] + (0.12 if side == 0 else -0.12)
        way = rng.normal(0, 0.22, 3)
        way[long] = -1 if side == 0 else 1
        m.bar(a, a + way * rng.uniform(0.25, 0.5), 0.022, "metal")
    return m.solids


# ---- the scene ----
created = []


def add(kind, name, at, turn=((1, 0, 0), (0, 1, 0), (0, 0, 1)), size=(1, 1, 1), **more):
    rows = [round(v, 4) + 0.0 for i in range(3) for v in (*(turn[i][j] * size[j] for j in range(3)), at[i])]
    created.append({"uid": len(created) + 1, "kind": kind, "name": name, "world": rows, "hidden": False, **more})


def sun(yaw, pitch):
    y, x = math.radians(yaw), math.radians(pitch)
    a = [[math.cos(y), 0, math.sin(y)], [0, 1, 0], [-math.sin(y), 0, math.cos(y)]]
    b = [[1, 0, 0], [0, math.cos(x), -math.sin(x)], [0, math.sin(x), math.cos(x)]]
    return [[sum(a[i][k] * b[k][j] for k in range(3)) for j in range(3)] for i in range(3)]


def scene(made):
    # What lies under the city, and the sea round it.
    e = layout.EDGE + layout.BAY
    for name, lo, hi, material in (("Earth", (-e + 0.3, -12, -e + 0.3), (e - 0.3, -0.23, e - 0.3), "Earth"),
                                   ("Quay +x", (e - 0.3, -12, -e), (e, -0.05, e), "Quay"), ("Quay -x", (-e, -12, -e), (-e + 0.3, -0.05, e), "Quay"),
                                   ("Quay +z", (-e + 0.3, -12, e - 0.3), (e - 0.3, -0.05, e), "Quay"), ("Quay -z", (-e + 0.3, -12, -e), (e - 0.3, -0.05, -e + 0.3), "Quay"),
                                   ("Seabed", (-600, -14, -600), (600, -12, 600), "Earth")):
        add("primitive", name, [(a + b) / 2 for a, b in zip(lo, hi)], size=[b - a for a, b in zip(lo, hi)], mesh="cube", material=f"Assets/Materials/{material}.fmat",
            collider={"shape": "box", "center": [0, 0, 0], "size": [1, 1, 1], "friction": 0.8, "bounciness": 0})
    add("water", "Sea", (0, -2.2, 0), water={"shape": "ocean", "material": "builtin:Ocean", "buoyancy": True,
                                               "overrides": {"waves": "gerstner", "windSpeed": 3, "crestFoam": 0, "clarity": 5}})
    for part, name, at, yaw in layout.City().make():
        box = made[part].box
        more = {}
        if box:
            lo, hi = box
            more["collider"] = {"shape": "box", "center": [round((a + b) / 2, 4) for a, b in zip(lo, hi)], "size": [round(b - a, 4) for a, b in zip(lo, hi)], "friction": 0.6, "bounciness": 0}
        add("primitive", name, at, layout.turned(yaw), mesh=part, **more)
    turn = sun(66, -38)
    add("light", "Sun", (0, 80, 0), turn, light={"type": "directional", "color": [1, 0.88, 0.72], "intensity": 9, "range": 0, "shadows": True})
    with open(os.path.join(ROOT, "Scenes", "Main.edits.json"), "w", encoding="utf-8", newline="\n") as f:
        f.write(f'{{"version":2,"nextUid":{len(created) + 1},"instances":[],"created":[\n' + ",\n".join(json.dumps(c, separators=(",", ":")) for c in created) + '\n],"lights":[]}\n')


# ---- materials ----
def materials():
    for name, color, roughness in (("Earth", (0.2, 0.15, 0.1), 1),):
        write_json(f"Assets/Materials/{name}.fmat", {
            "format": 1, "name": name, "baseColor": [*color, 1], "metallic": 0, "roughness": roughness,
            "acoustic": {"preset": "concrete"}, "surface": {"preset": "concrete"}})
    shelf = "Assets/Materials/Textures/Concrete Floor Worn 001/"
    write_json("Assets/Materials/Quay.fmat", {
        "format": 1, "name": "Quay", "baseColor": [0.8, 0.8, 0.8, 1], "metallic": 0, "roughness": 1, "size": [3, 3],
        "textures": {"baseColor": shelf + "color.jpg", "normal": shelf + "normal.jpg", "metallicRoughness": shelf + "arm.jpg"},
        "acoustic": {"preset": "concrete"}, "surface": {"preset": "concrete"}})
    sheets.make(os.path.join(CITY, "Textures"))


# ---- effects ----
def between(a, b):
    return {"mode": "range", "a": a, "b": b}


def over_life(*keys):
    return {"mode": "curve", "curveA": [list(k) for k in keys]}


def fade(colors, alphas):
    return {"mode": "gradient", "gradientA": {"colors": [list(c) for c in colors], "alphas": [list(a) for a in alphas]}}


def noise(n, cells, rng):
    small = (rng.random((cells + 1, cells + 1)) * 255).astype(np.uint8)
    return np.asarray(Image.fromarray(small).resize((n, n), Image.BICUBIC), dtype=np.float32) / 255


# (none emits by itself: Scripts/Effects.cs asks for bursts and puts them where things happen)
QUIET = {"loop": True, "burst": 0, "rate": 0}
EFFECTS = {
    "Flash": {
        "particleEffect": {
            "maxParticles": 64, "lifetime": between(0.16, 0.26), "color": True, "brightness": 14,
            "gradient": fade([(0, 1, 0.92, 0.75), (0.4, 1, 0.55, 0.15), (1, 0.8, 0.2, 0.05)], [(0, 1), (0.5, 0.8), (1, 0)]),
            "size": True, "initialScale": between(2, 2.8), "scale": over_life((0, 0.4), (0.3, 1), (1, 0.8))},
        "particleSphereEmitter": {**QUIET, "radius": 0.1, "velocity": 0},
        "particleSprite": {"material": "Assets/Effects/Glow.fmat", "blend": "additive"},
        "particleLight": {"lightColor": [1, 0.55, 0.2, 1], "intensity": over_life((0, 900), (1, 0)), "range": 40, "maxLights": 6}},
    "Fire": {
        "particleEffect": {
            "maxParticles": 700, "lifetime": between(0.45, 1.1), "damping": 2.2, "rotation": True, "initialRoll": between(0, 360),
            "roll": between(-90, 90), "color": True, "brightness": 6,
            "gradient": fade([(0, 1, 0.8, 0.4), (0.35, 1, 0.38, 0.07), (0.7, 0.45, 0.09, 0.02), (1, 0.05, 0.03, 0.03)],
                             [(0, 0.9), (0.5, 0.75), (1, 0)]),
            "size": True, "initialScale": between(0.8, 1.7), "scale": over_life((0, 0.5), (0.4, 1.2), (1, 1.9)),
            "force": True, "forceDirection": [0, 4, 0]},
        "particleSphereEmitter": {**QUIET, "radius": 0.6, "velocity": between(1, 6)},
        "particleSprite": {"material": "Assets/Effects/Puff.fmat", "blend": "additive", "depthFeather": 0.8}},
    "Sparks": {
        "particleEffect": {
            "maxParticles": 2000, "lifetime": between(0.5, 1.6), "damping": 0.8, "color": True, "brightness": 12,
            "gradient": fade([(0, 1, 0.85, 0.5), (0.5, 1, 0.45, 0.1), (1, 0.6, 0.1, 0.02)], [(0, 1), (0.7, 1), (1, 0)]),
            "size": True, "initialScale": between(0.12, 0.3), "scale": over_life((0, 1), (1, 0.2)),
            "force": True, "forceDirection": [0, -9.81, 0]},
        "particleSphereEmitter": {**QUIET, "radius": 0.5, "velocity": between(4, 16)},
        "particleSprite": {"material": "Assets/Effects/Glow.fmat", "blend": "additive", "alignment": "velocity", "stretch": 0.06}},
    "Smoke": {
        "particleEffect": {
            "maxParticles": 260, "lifetime": between(3, 6), "randomVelocity": 0.8, "damping": 1.6, "rotation": True,
            "initialRoll": between(0, 360), "roll": between(-14, 14), "color": True,
            "gradient": fade([(0, 0.2, 0.14, 0.1), (0.2, 0.09, 0.085, 0.085), (1, 0.2, 0.2, 0.21)], [(0, 0), (0.1, 0.75), (0.5, 0.45), (1, 0)]),
            "size": True, "initialScale": between(1.6, 2.6), "scale": over_life((0, 0.5), (0.3, 1.4), (1, 2.6)),
            "force": True, "forceDirection": [0.5, 1.3, 0]},
        "particleSphereEmitter": {**QUIET, "radius": 1, "velocity": between(0.5, 3)},
        "particleSprite": {"material": "Assets/Effects/Puff.fmat", "blend": "alpha", "lit": True, "depthFeather": 1.5}},
    # Concrete dust: what a building falling down mostly looks like.
    "Dust": {
        "particleEffect": {
            "maxParticles": 3500, "lifetime": between(4, 10), "randomVelocity": 0.7, "damping": 1.4, "rotation": True,
            "initialRoll": between(0, 360), "roll": between(-10, 10), "color": True,
            "gradient": fade([(0, 0.5, 0.46, 0.41), (1, 0.6, 0.57, 0.53)], [(0, 0), (0.08, 0.6), (0.5, 0.36), (1, 0)]),
            "size": True, "initialScale": between(1.4, 2.6), "scale": over_life((0, 0.5), (0.25, 1.5), (1, 3)),
            "force": True, "forceDirection": [0.4, 0.15, 0]},
        "particleSphereEmitter": {**QUIET, "radius": 1.2, "velocity": between(0.4, 3)},
        "particleSprite": {"material": "Assets/Effects/Puff.fmat", "blend": "alpha", "lit": True, "depthFeather": 1.5}},
}


def effects():
    rng = np.random.default_rng(7)
    a = (np.arange(256) + 0.5) / 128 - 1
    x, y = np.meshgrid(a, a)
    r = np.sqrt(x * x + y * y)
    ragged = r + 0.32 * (noise(256, 6, rng) - 0.5) + 0.16 * (noise(256, 15, rng) - 0.5)
    puff = np.clip((0.86 - ragged) / 0.7, 0, 1) ** 1.3 * (0.5 + 0.5 * noise(256, 9, rng)) * np.clip((1 - r) * 5, 0, 1)
    for name, alpha in (("Glow", np.clip(1 - r, 0, 1) ** 2.2), ("Puff", puff / puff.max())):
        image = np.full((256, 256, 4), 255, np.uint8)
        image[..., 3] = np.clip(alpha, 0, 1) * 255
        Image.fromarray(image, "RGBA").save(os.path.join(ROOT, "Assets", "Effects", name.lower() + ".png"))
        write_json(f"Assets/Effects/{name}.fmat", {
            "format": 1, "name": name, "baseColor": [1, 1, 1, 1], "metallic": 0, "roughness": 1, "alpha": "blend",
            "textures": {"baseColor": f"Assets/Effects/{name.lower()}.png"}})
    for name, parts in EFFECTS.items():
        write_json(f"Assets/Effects/{name}.fprefab",
                   {"format": 1, "name": name, "entities": [{"id": "0", "name": name, "kind": "empty", **parts}]})


# ---- sounds ----
def sounds():
    for name, stem, numbers, volume, pitch, near, far, most, cooldown in (
            ("Boom", "lowFrequency_explosion", (0, 1), 2, -5, 30, 400, 4, 60),
            ("Crack", "explosionCrunch", (0, 1, 2, 3, 4), -5, -4, 18, 250, 6, 45),
            ("Glass", "glass", (1, 2, 3, 4), -9, -3, 14, 160, 8, 35)):
        write_json(f"Assets/Audio/{name}.fsound", {
            "format": 1, "name": name, "clips": [f"Assets/Audio/Clips/{stem}_{n:03d}.ogg" for n in numbers],
            "volume": volume, "volumeRandom": 2, "pitch": pitch, "pitchRandom": 2, "selection": "shuffle", "spatial": True,
            "minDistance": near, "maxDistance": far, "occlusion": False, "transmission": False, "reflections": False,
            "bus": "sfx", "maxInstances": most, "cooldown": cooldown})


scene(parts())
materials()
effects()
sounds()
print(f"{len(created)} things in the scene, {len(EFFECTS)} effects")
