# Writes Scenes/Main.edits.json and the materials: a floor, a round tub of 24 walls, and the propeller (its
# body, "Propeller", has its shapes from Scripts/Rotor.cs; "Blades" is what is seen of it).
#   python Tools/build_scene.py
import json
import math
import os

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
WALLS, RADIUS, HEIGHT = 24, 14.0, 8.0
HUB_HEIGHT, BLADES, BLADE = 1.7, 3, (10.6, 0.3, 2.0)  # (length, thickness, width: as in Rotor.cs)
PITCH, BLADE_MIDDLE = math.radians(-35), 6.2

created = []


def mul(a, b):
    return [[sum(a[i][k] * b[k][j] for k in range(3)) for j in range(3)] for i in range(3)]


def about_x(a):
    return [[1, 0, 0], [0, math.cos(a), -math.sin(a)], [0, math.sin(a), math.cos(a)]]


def about_y(a):
    return [[math.cos(a), 0, math.sin(a)], [0, 1, 0], [-math.sin(a), 0, math.cos(a)]]


def add(kind, name, at, turn=((1, 0, 0), (0, 1, 0), (0, 0, 1)), size=(1, 1, 1), parent=None, **more):
    rows = [round(v, 5) for i in range(3) for v in (*(turn[i][j] * size[j] for j in range(3)), at[i])]
    e = {"uid": len(created) + 1, "kind": kind, "name": name, "local" if parent else "world": rows, "hidden": False}
    if parent:
        e["parent"] = f"c{parent}"
    e.update(more)
    created.append(e)
    return e["uid"]


def box(name, at, material, solid=True, **more):
    if solid:
        more["collider"] = {"shape": "box", "center": [0, 0, 0], "size": [1, 1, 1], "friction": 0.5, "bounciness": 0}
    return add("primitive", name, at, mesh="cube", material=f"Assets/Materials/{material}.fmat", **more)


add("light", "Sun", (0, 30, 0), mul(about_y(math.radians(35)), about_x(math.radians(-55))),
    light={"type": "directional", "color": [1, 0.95, 0.88], "intensity": 4, "range": 0, "shadows": True})
box("Floor", (0, -0.5, 0), "Floor", size=(80, 1, 80))
width = 2 * (RADIUS + 0.5) * math.tan(math.pi / WALLS) + 0.02
for i in range(WALLS):
    a = 2 * math.pi * i / WALLS
    box(f"Wall {i + 1}", ((RADIUS + 0.25) * math.sin(a), HEIGHT / 2, (RADIUS + 0.25) * math.cos(a)), "Wall",
        turn=about_y(a), size=(width, HEIGHT, 0.5))
add("empty", "Propeller", (0, HUB_HEIGHT, 0), scripts=[{"class": "Propeller.Rotor", "properties": {"Speed": 1.5}}],
    body={"mass": 1, "linearDamping": 0, "angularDamping": 0, "gravityScale": 0, "kinematic": True},
    collider={"shape": "sphere", "center": [0, 0, 0], "size": [1, 1, 1], "friction": 0.5, "bounciness": 0})
blades = add("empty", "Blades", (0, HUB_HEIGHT, 0))
box("Hub", (0, 0, 0), "Hub", solid=False, parent=blades, size=(1.6, 1.2, 1.6))
for i in range(BLADES):
    a = 2 * math.pi * i / BLADES
    box(f"Blade {i + 1}", (BLADE_MIDDLE * math.cos(a), 0, -BLADE_MIDDLE * math.sin(a)), "Blade", solid=False,
        parent=blades, turn=mul(about_y(a), about_x(PITCH)), size=BLADE)

with open(os.path.join(ROOT, "Scenes", "Main.edits.json"), "w", newline="\n") as f:
    json.dump({"version": 2, "nextUid": len(created) + 1, "instances": [], "created": created, "lights": []}, f, indent=1)
    f.write("\n")
for name, color, metallic, roughness in (("Floor", (0.16, 0.17, 0.19), 0, 0.85), ("Wall", (0.32, 0.36, 0.42), 0, 0.6),
                                         ("Blade", (0.95, 0.45, 0.08), 0, 0.35), ("Hub", (0.5, 0.52, 0.55), 1, 0.35)):
    with open(os.path.join(ROOT, "Assets", "Materials", name + ".fmat"), "w", newline="\n") as f:
        json.dump({"format": 1, "name": name, "baseColor": [*color, 1], "metallic": metallic, "roughness": roughness}, f, indent=2)
        f.write("\n")
