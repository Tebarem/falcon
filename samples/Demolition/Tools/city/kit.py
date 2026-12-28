"""The city's parts. A wall panel is 4 m wide, its foot at y 0 and its outer face at z 0, looking along +z; a floor is
4 x 4 m with its top at y 0; what stands in the street stands at y 0.

Each part is solids with tags: what has one tag breaks together ("mass" into chunks, "glass" into shards, ...).
"""
import math

import numpy as np

from shapes import Maker, part_planes
from sheets import SIGNS, Regions

BAY, STOREY, GROUND = 4.0, 3.2, 4.0
THICK = 0.3
# How large the pieces of each kind are, about (metres).
SIZES = {"mass": 1.2, "glass": 1.05, "frame": 2.6, "metal": 2.5, "wood": 1.7, "thing": 1.25, "leaf": 1.3, "body": 1.35, "wheel": 2.0}


class Part:
    def __init__(self, name, sheet, maker, kind, box=None, size=None, whole=False):
        self.name, self.sheet, self.solids, self.kind, self.look = name, sheet, maker.solids, kind, maker.look
        self.box = box  # its collider: (lo, hi); None: nothing runs into it
        self.size = size or {}
        self.whole = whole  # a blast some way off throws it as it is (a car)
        sides = {"wall": (0, 1), "slab": (0, 2), "ground": (0, 2)}.get(kind, ())
        part_planes(self.solids, [(a, box[k][a]) for a in sides for k in (0, 1)])


def window(m, x0, x1, y0, y1, glass, z=-0.16, bars=(), rails=(), frame=0.07, region="frame"):
    """A framed window in an opening: `bars` upright and `rails` across, at those places between 0 and 1."""
    d = 0.09
    m.box((x0, y0, z - d), (x0 + frame, y1, z), region, 0.008, tag="frame")
    m.box((x1 - frame, y0, z - d), (x1, y1, z), region, 0.008, tag="frame")
    m.box((x0 + frame, y0, z - d), (x1 - frame, y0 + frame, z), region, 0.008, tag="frame")
    m.box((x0 + frame, y1 - frame, z - d), (x1 - frame, y1, z), region, 0.008, tag="frame")
    xs = [x0 + frame] + [x0 + (x1 - x0) * b for b in bars] + [x1 - frame]
    ys = [y0 + frame] + [y0 + (y1 - y0) * r for r in rails] + [y1 - frame]
    for x in xs[1:-1]:
        m.box((x - frame * 0.4, y0 + frame, z - d * 0.9), (x + frame * 0.4, y1 - frame, z - 0.01), region, 0.006, tag="frame")
    for y in ys[1:-1]:
        m.box((x0 + frame, y - frame * 0.4, z - d * 0.9), (x1 - frame, y + frame * 0.4, z - 0.012), region, 0.006, tag="frame")
    whole = m.box((x0 + frame * 0.5, y0 + frame * 0.5, z - 0.06), (x1 - frame * 0.5, y1 - frame * 0.5, z - 0.035), glass, front=glass, tag="glass")
    return whole


def opening(m, x0, x1, y0, y1, height, region="wall", x=(-2, 2), z=-THICK, core="core"):
    """A wall with a hole in it."""
    parts = [((x[0], 0), (x0, height)), ((x1, 0), (x[1], height)), ((x0, 0), (x1, y0)), ((x0, y1), (x1, height))]
    for (a, b), (c, d) in parts:
        if c - a > 0.01 and d - b > 0.01:
            m.box((a, b, z), (c, d, 0), region, core=core)
    for a, b in ((x0, x0 + 0.015), (x1 - 0.015, x1)):  # (the reveal, plastered)
        if y1 - y0 > 0.1:
            m.box((a, y0, z), (b, y1, -0.02), "trim" if region == "wall" else region, core=core)


def facade(style):
    """The wall panels of a kind of building."""
    regions = Regions("facade")
    out = []

    def part(name, maker, kind="wall", height=STOREY, box=None, **more):
        out.append(Part(f"{style}_{name}", style, maker, kind, box or ((-2, 0, -THICK), (2, height, 0)), **more))

    def new():
        return Maker(regions)

    # ---- upper storeys
    if style == "Brick":
        for i, (glass, extra) in enumerate((("glass1", ""), ("glass0", "ac"), ("glass3", ""), ("glass2", "escape"), ("glass4", "box"))):
            m = new()
            opening(m, -0.72, 0.72, 0.85, 2.5, STOREY)
            m.box((-0.92, 2.5, -0.12), (0.92, 2.78, 0.05), "trim", 0.015, core="trim")
            m.box((-0.14, 2.5, 0.03), (0.14, 2.86, 0.1), "trim", 0.015, core="trim")
            m.box((-0.9, 0.73, -0.2), (0.9, 0.85, 0.1), "trim", 0.015, core="trim")
            window(m, -0.7, 0.7, 0.86, 2.49, glass, rails=(0.5,))
            m.box((-2, 3.02, 0), (2, 3.12, 0.045), "wall", 0.01, core="wall")
            if extra == "ac":
                m.box((-0.36, 0.9, -0.2), (0.36, 1.32, 0.32), "white", 0.02, tag="metal", core="metal")
                m.box((-0.3, 0.95, 0.32), (0.3, 1.27, 0.335), "metal", tag="metal", core="metal")
            if extra == "box":
                m.box((-0.75, 0.66, 0.1), (0.75, 0.92, 0.36), "door", 0.01, tag="wood", core="door")
            if extra == "escape":
                balcony(m, 1.35, "metal")
                for k in range(11):  # its ladder, down to the one below
                    m.box((1.2, 0.05 + k * 0.29, 0.86), (1.62, 0.08 + k * 0.29, 0.89), "metal", tag="metal", core="metal")
                for x in (1.2, 1.6):
                    m.box((x, 0, 0.85), (x + 0.03, STOREY, 0.9), "metal", tag="metal", core="metal")
            part(f"Window{i}", m)
        m = new()
        cut = [(-2, -1.62), (-0.42, 0.42), (1.62, 2)]
        for a, b in cut:
            m.box((a, 0.85, -THICK), (b, 2.5, 0), "wall", core="core")
        m.box((-2, 0, -THICK), (2, 0.85, 0), "wall", core="core")
        m.box((-2, 2.5, -THICK), (2, STOREY, 0), "wall", core="core")
        for x, glass in ((-1.02, "glass0"), (1.02, "glass1")):
            m.box((x - 0.75, 2.5, -0.12), (x + 0.75, 2.74, 0.05), "trim", 0.015, core="trim")
            m.box((x - 0.73, 0.74, -0.2), (x + 0.73, 0.85, 0.09), "trim", 0.015, core="trim")
            window(m, x - 0.6, x + 0.6, 0.86, 2.49, glass, rails=(0.5,))
        m.box((-2, 3.02, 0), (2, 3.12, 0.045), "wall", 0.01, core="wall")
        part("Pair", m)
    elif style == "Stone":
        for i, (glass, extra) in enumerate((("glass1", ""), ("glass4", ""), ("glass0", "balcony"), ("glass3", ""))):
            m = new()
            opening(m, -0.68, 0.68, 0.55 if extra != "balcony" else 0.06, 2.55, STOREY)
            low = 0.55 if extra != "balcony" else 0.06
            for x0, x1 in ((-0.9, -0.68), (0.68, 0.9)):
                m.box((x0, low, -0.1), (x1, 2.55, 0.07), "trim", 0.02, core="trim")
            m.box((-0.98, 2.55, -0.1), (0.98, 2.78, 0.1), "trim", 0.02, core="trim")
            m.prism([(2.78, -0.05), (2.78, 0.2), (2.84, 0.24), (2.9, 0.24), (2.9, -0.05)], 0, -1.08, 1.08, "trim", core="trim")
            if low > 0.1:
                m.box((-1.0, 0.4, -0.2), (1.0, 0.55, 0.14), "trim", 0.02, core="trim")
                for x in (-0.8, 0.62):
                    m.box((x, 0.2, 0), (x + 0.18, 0.4, 0.1), "trim", 0.02, core="trim")
            window(m, -0.66, 0.66, low + 0.01, 2.54, glass, bars=(0.5,), rails=(0.72,))
            if extra == "balcony":
                m.box((-1.4, -0.08, 0), (1.4, 0.06, 0.8), "trim", 0.03, core="trim")
                m.box((-1.38, 0.92, 0.66), (1.38, 1.02, 0.78), "trim", 0.02, core="trim")
                for k in range(11):
                    x = -1.26 + k * 0.252
                    m.cylinder((0.72, x), 1, 0.055, 0.06, 0.92, "trim", sides=8, core="trim")
                for x in (-1.36, 1.26):
                    m.box((x, 0.06, 0), (x + 0.1, 0.92, 0.1), "trim", core="trim")
                    m.box((x, 0.92, 0), (x + 0.1, 1.02, 0.66), "trim", core="trim")
            part(f"Window{i}", m)
        m = new()
        m.box((-2, 0, -THICK), (2, STOREY, 0), "wall", core="core")
        m.box((-0.85, 0.5, 0), (0.85, 2.6, 0.05), "trim", 0.03, core="trim")
        part("Blank", m)
    elif style == "Plaster":
        for i, (glass, extra) in enumerate((("glass0", ""), ("glass2", ""), ("glass1", "balcony"), ("glass3", "balcony"), ("glass4", ""))):
            m = new()
            if extra == "balcony":
                opening(m, -1.5, 1.1, 0.04, 2.5, STOREY)
                window(m, -1.48, 1.08, 0.05, 2.49, glass, bars=(0.34, 0.67), frame=0.06)
                m.box((-1.95, -0.1, 0), (1.95, 0.04, 1.35), "wall", 0.015, core="core")
                m.box((-1.9, 0.14, 1.27), (1.9, 0.98, 1.29), "glass5", tag="glass", core="glass5")
                m.box((-1.93, 0.98, 1.24), (1.93, 1.03, 1.32), "frame", 0.008, tag="metal", core="metal")
                for x in (-1.93, -0.65, 0.65, 1.88):
                    m.box((x, 0.04, 1.24), (x + 0.05, 0.98, 1.3), "frame", tag="metal", core="metal")
                for x in (-1.93, 1.88):
                    m.box((x, 0.98, 0), (x + 0.05, 1.03, 1.24), "frame", tag="metal", core="metal")
                    m.box((x + 0.015, 0.1, 0.05), (x + 0.035, 0.98, 1.24), "glass5", tag="glass", core="glass5")
                m.box((1.3, 0.04, 0.5), (1.6, 0.32, 0.8), "door", 0.02, tag="wood", core="door")
            else:
                opening(m, -1.55, 1.55, 0.95, 2.45, STOREY)
                m.box((-1.62, 0.9, -0.2), (1.62, 0.95, 0.06), "metal", 0.006, tag="metal", core="metal")
                window(m, -1.54, 1.54, 0.96, 2.44, glass, bars=(0.33, 0.67) if i % 2 else (0.5,), frame=0.06)
                m.box((1.55, 0.95, 0), (1.98, 2.45, 0.05), "trim", 0.01, tag="wood", core="trim")
                m.box((-1.98, 0.95, 0), (-1.55, 2.45, 0.05), "trim", 0.01, tag="wood", core="trim")
            part(f"Window{i}", m)
        m = new()
        m.box((-2, 0, -THICK), (2, STOREY, 0), "wall", core="core")
        for k in range(8):
            m.box((-0.9 + k * 0.24, 0.1, 0), (-0.76 + k * 0.24, 3.1, 0.08), "trim", 0.01, tag="wood", core="trim")
        part("Blank", m)
    else:  # Office
        for i, looks in enumerate((("glass0", "glass2", "glass5", "glass0"), ("glass5", "glass0", "glass4", "glass2"), ("glass3", "glass5", "glass0", "glass5"))):
            m = new()
            m.box((-2, 0, -THICK), (2, 0.72, -0.05), "trim", core="core")
            m.box((-2, 0.72, -THICK), (2, 0.8, 0.0), "metal", 0.01, tag="metal", core="metal")
            for k, glass in enumerate(looks):
                x = -2 + k
                m.box((x + 0.03, 0.78, -0.14), (x + 0.97, 3.1, -0.1), glass, front=glass, tag="glass")
                m.box((x + 0.03, 0.03, -0.05), (x + 0.97, 0.72, -0.03), "trim", 0.008, tag="metal", core="metal")
            for k in range(5):
                x = -2 + k
                m.box((max(x - 0.04, -2), 0, -0.2), (min(x + 0.04, 2), STOREY, 0.09), "metal", 0.008, tag="metal", core="metal")
            m.box((-2, 3.06, -0.28), (2, STOREY, 0.05), "metal", 0.01, tag="metal", core="metal")
            part(f"Window{i}", m)

    # ---- the ground floor: shops, an entrance, a plain one
    for i in range(4):
        m = new()
        sign = f"sign{(i * 2 + {'Brick': 0, 'Stone': 1, 'Plaster': 0, 'Office': 1}[style]) % len(SIGNS)}"
        for x0, x1 in ((-2, -1.72), (1.72, 2)):
            m.box((x0, 0, -THICK), (x1, GROUND, 0.06), "wall", core="core")
            m.box((x0 - 0.0, 0, 0.06), (x1, 0.35, 0.1), "trim", 0.01, core="trim")
        m.box((-1.72, 3.0, -THICK), (1.72, GROUND, 0), "wall", core="core")
        m.box((-1.72, 0, -THICK), (1.72, 0.45, 0) if i % 2 == 0 else (0.62, 0.45, 0), "door" if style != "Office" else "metal", 0.015, tag="mass", core="core")
        m.box((-1.78, 3.08, 0), (1.78, 3.68, 0.1), "metal", tag="metal", core="metal", front=sign)
        m.box((-1.9, 3.68, 0), (1.9, 3.78, 0.2), "trim", 0.02, core="trim")
        if i % 2 == 0:
            window(m, -1.7, 1.7, 0.46, 2.99, "glass3" if i == 0 else "glass0", bars=(0.33, 0.67), rails=(0.78,))
        else:
            window(m, -1.7, 0.6, 0.46, 2.99, "glass5", bars=(0.5,), rails=(0.78,))
            door(m, 0.62, 1.7, 2.99)
        if i != 3 and style != "Office":  # an awning
            m.prism([(2.95, 0.08), (2.35, 1.15), (2.38, 1.18), (3.02, 0.1)], 0, -1.8, 1.8, "awning", tag="metal", core="awning")
            m.box((-1.8, 2.2, 1.14), (1.8, 2.37, 1.16), "awning", tag="metal", core="awning")
        part(f"Shop{i}", m, height=GROUND)
    m = new()
    opening(m, -0.95, 0.95, 0.02, 2.95, GROUND)
    door(m, -0.93, 0, 2.94)
    door(m, 0, 0.93, 2.94)
    for x0, x1 in ((-1.25, -0.95), (0.95, 1.25)):
        m.box((x0, 0, -0.1), (x1, 2.95, 0.1), "trim", 0.02, core="trim")
    m.box((-1.4, 2.95, -0.1), (1.4, 3.3, 0.5), "trim", 0.03, core="trim")
    m.box((-1.3, 0, 0), (1.3, 0.14, 0.55), "trim", 0.02, core="trim")
    for x in (-1.6, 1.6):
        m.box((x - 0.08, 2.1, 0), (x + 0.08, 2.5, 0.16), "white", 0.02, tag="metal", core="metal")
    part("Door", m, height=GROUND)
    m = new()
    opening(m, -0.7, 0.7, 1.9, 2.8, GROUND)
    window(m, -0.69, 0.69, 1.91, 2.79, "glass4", bars=(0.5,))
    m.box((-0.85, 1.78, -0.1), (0.85, 1.9, 0.08), "trim", 0.015, core="trim")
    m.box((-2, 0, 0), (2, 0.5, 0.06), "trim", 0.015, core="trim")
    part("Back", m, height=GROUND)

    # ---- corners, and round the roof
    for name, height in (("Corner", STOREY), ("CornerLow", GROUND)):
        m = new()
        if style in ("Brick", "Stone"):
            for k in range(8):
                y0, y1 = height * k / 8, height * (k + 1) / 8
                w = 0.2 if k % 2 else 0.175
                m.box((-w, y0 + 0.01, -w), (w, y1 - 0.01, w), "trim", 0.02, core="trim")
        else:
            m.box((-0.17, 0, -0.17), (0.17, height, 0.17), "wall" if style == "Plaster" else "metal", 0.02, core="core")
        part(name, m, "corner", height, box=((-0.17, 0, -0.17), (0.17, height, 0.17)), size={"mass": 0.8})
    m = new()
    if style in ("Brick", "Stone"):
        m.box((-2, 0, -THICK), (2, 0.95, 0), "wall", core="core")
        m.prism([(0.35, 0), (0.35, 0.1), (0.5, 0.16), (0.55, 0.42), (0.68, 0.46), (0.68, 0)], 0, -2, 2, "trim", core="trim")
        for k in range(10):
            m.box((-1.92 + k * 0.4, 0.2, 0), (-1.76 + k * 0.4, 0.37, 0.14), "trim", 0.015, core="trim")
        m.box((-2, 0.95, -0.36), (2, 1.07, 0.07), "trim", 0.02, core="trim")
    else:
        m.box((-2, 0, -THICK), (2, 0.8, 0), "wall" if style == "Plaster" else "trim", core="core")
        m.box((-2, 0.8, -0.35), (2, 0.86, 0.04), "metal", 0.01, tag="metal", core="metal")
        for x in (-1.98, 0):
            m.box((x, 0.86, -0.17), (x + 0.04, 1.35, -0.13), "metal", tag="metal", core="metal")
        m.box((-2, 1.32, -0.18), (2, 1.37, -0.12), "metal", tag="metal", core="metal")
    part("Parapet", m, "parapet", 1.0, box=((-2, 0, -THICK), (2, 1.0, 0)))
    return out


def door(m, x0, x1, y1):
    m.box((x0, 0.03, -0.24), (x0 + 0.13, y1, -0.15), "door", 0.01, tag="wood", core="door")
    m.box((x1 - 0.13, 0.03, -0.24), (x1, y1, -0.15), "door", 0.01, tag="wood", core="door")
    m.box((x0 + 0.13, 0.03, -0.24), (x1 - 0.13, 0.75, -0.16), "door", 0.02, tag="wood", core="door")
    m.box((x0 + 0.13, 2.1, -0.24), (x1 - 0.13, 2.22, -0.15), "door", 0.01, tag="wood", core="door")
    m.box((x0 + 0.13, 0.75, -0.21), (x1 - 0.13, 2.1, -0.185), "glass0", front="glass0", tag="glass")
    m.box((x0 + 0.13, 2.22, -0.21), (x1 - 0.13, y1, -0.185), "glass5", front="glass5", tag="glass")
    m.box((x1 - 0.1, 1.0, -0.15), (x1 - 0.06, 1.35, -0.09), "metal", 0.008, tag="metal", core="metal")


def balcony(m, half, region):
    """A fire escape's landing."""
    m.box((-half, 0.02, 0), (half + 0.35, 0.07, 0.95), region, tag="metal", core="metal")
    for y in (0.45, 0.95):
        m.box((-half, y, 0.91), (half + 0.35, y + 0.035, 0.945), region, tag="metal", core="metal")
        for x in (-half, half + 0.315):
            m.box((x, y, 0), (x + 0.035, y + 0.035, 0.91), region, tag="metal", core="metal")
    for k in range(13):
        x = -half + k * (2 * half + 0.32) / 12
        m.box((x, 0.07, 0.915), (x + 0.02, 0.95, 0.935), region, tag="metal", core="metal")
    for x in (-half + 0.1, half + 0.1):
        m.bar((x, 0.03, 0.85), (x, -0.7, 0.02), 0.05, region)


def insides():
    regions = Regions("inside")
    out = []

    def table(m, x, z, w, d, h, top="oak", legs="steel", y=0):
        m.box((x - w / 2, y + h - 0.05, z - d / 2), (x + w / 2, y + h, z + d / 2), top, 0.008, tag="thing", core=top)
        for sx in (-1, 1):
            for sz in (-1, 1):
                a, b = x + sx * (w / 2 - 0.06), z + sz * (d / 2 - 0.06)
                m.box((a - 0.025, y, b - 0.025), (a + 0.025, y + h - 0.05, b + 0.025), legs, tag="thing", core=legs)

    def chair(m, x, z, cloth):
        m.box((x - 0.24, 0.4, z - 0.24), (x + 0.24, 0.48, z + 0.24), cloth, 0.02, tag="thing", core=cloth)
        m.box((x - 0.23, 0.48, z + 0.18), (x + 0.23, 0.98, z + 0.24), cloth, 0.02, tag="thing", core=cloth)
        m.box((x - 0.03, 0, z - 0.03), (x + 0.03, 0.4, z + 0.03), "steel", tag="thing", core="steel")
        m.box((x - 0.22, 0, z - 0.03), (x + 0.22, 0.05, z + 0.03), "black", tag="thing", core="black")
        m.box((x - 0.03, 0, z - 0.22), (x + 0.03, 0.05, z + 0.22), "black", tag="thing", core="black")

    def slab(m, top):
        m.box((-2, -0.05, -2), (2, 0, 2), top, core="core")
        m.box((-2, -0.26, -2), (2, -0.05, 2), "core", core="core", skip="")
        m.box((-1.98, -0.3, -1.98), (1.98, -0.26, 1.98), "ceiling", core="ceiling")
        m.box((-0.6, -0.33, -0.3), (0.6, -0.3, 0.3), "lamp", tag="glass", core="white")

    def part(name, m, kind="slab"):
        out.append(Part(name, "Inside", m, kind, ((-2, -0.3, -2), (2, 0, 2)), {"mass": 1.35}))

    m = Maker(regions)
    slab(m, "wall")
    m.box((-1.0, 0, -1.5), (1.0, 0.42, -0.62), "blue", 0.05, tag="thing", core="blue")
    m.box((-1.0, 0.42, -1.5), (1.0, 0.85, -1.26), "blue", 0.05, tag="thing", core="blue")
    for x in (-1.0, 0.8):
        m.box((x, 0.42, -1.26), (x + 0.2, 0.6, -0.62), "blue", 0.04, tag="thing", core="blue")
    table(m, 0, 0.15, 1.1, 0.6, 0.42)
    m.box((-0.8, 0, 1.35), (0.8, 0.5, 1.75), "dark", 0.01, tag="thing", core="dark")
    m.box((-0.62, 0.55, 1.5), (0.62, 1.25, 1.56), "black", 0.01, tag="thing", core="black")
    part("SlabHome", m)
    m = Maker(regions)
    slab(m, "wall")
    m.box((-0.85, 0, -1.7), (0.85, 0.3, 0.35), "dark", 0.02, tag="thing", core="dark")
    m.box((-0.8, 0.3, -1.65), (0.8, 0.55, 0.3), "white", 0.06, tag="thing", core="white")
    m.box((-0.82, 0.5, -0.9), (0.82, 0.6, 0.34), "red", 0.04, tag="thing", core="red")
    m.box((-0.9, 0, -1.8), (0.9, 1.05, -1.7), "dark", 0.02, tag="thing", core="dark")
    m.box((-1.7, 0, 1.2), (-0.5, 2.0, 1.75), "oak", 0.01, tag="thing", core="oak")
    part("SlabBed", m)
    m = Maker(regions)
    slab(m, "carpet")
    for z in (-1.0, 1.0):
        table(m, 0, z, 1.6, 0.75, 0.74, "white")
        m.box((-0.3, 0.86, z - 0.24), (0.3, 1.24, z - 0.2), "black", front="screen", tag="thing", core="black")
        m.box((-0.05, 0.74, z - 0.26), (0.05, 0.9, z - 0.2), "black", tag="thing", core="black")
        chair(m, 0.05, z + 0.62 if z < 0 else z + 0.55, "blue" if z < 0 else "green")
    m.box((1.3, 0, -1.8), (1.75, 1.3, -0.9), "steel", 0.01, tag="thing", core="steel")
    part("SlabDesks", m)
    m = Maker(regions)
    slab(m, "trim")
    for z in (-1.1, 0.7):
        m.box((-1.4, 0, z), (1.4, 1.9, z + 0.4), "dark", front="books", tag="thing", core="dark")
    m.box((-1.7, 0, -1.8), (-1.2, 0.45, -1.35), "card", 0.01, tag="thing", core="card")
    m.box((1.2, 0, 1.4), (1.65, 0.4, 1.8), "card", 0.01, tag="thing", core="card")
    m.box((1.3, 0.4, 1.45), (1.6, 0.7, 1.75), "card", 0.01, tag="thing", core="card")
    part("SlabStore", m)
    m = Maker(regions)
    slab(m, "trim")
    table(m, 0, 0, 0.9, 0.9, 0.74, "oak")
    for x, z in ((-0.75, 0), (0.0, 0.72)):
        chair(m, x, z, "red")
    part("SlabPlain", m)

    for name, height in (("Column", STOREY - 0.3), ("ColumnLow", GROUND - 0.3)):
        m = Maker(regions)
        m.box((-0.22, 0, -0.22), (0.22, height, 0.22), "core", 0.02, core="core")
        out.append(Part(name, "Inside", m, "column", ((-0.22, 0, -0.22), (0.22, height, 0.22)), {"mass": 0.6}))
    return out


def roofs():
    out = []
    regions = Regions("props")

    def new():
        return Maker(regions)
    m = new()
    m.box((-2, -0.3, -2), (2, -0.04, 2), "concrete", core="concrete")
    m.box((-2, -0.04, -2), (2, 0, 2), "concrete", core="black")
    out.append(Part("Roof", "Props", m, "slab", ((-2, -0.3, -2), (2, 0, 2)), {"mass": 1.35}))
    m = new()
    m.box((-0.9, 0.15, -0.7), (0.9, 1.25, 0.7), "white", 0.03, tag="metal", core="metal")
    for x in (-0.45, 0.45):
        m.cylinder((0, x), 1, 0.34, 1.25, 1.33, "metal", tag="metal", core="metal", ends="black")
    for k in range(7):
        m.box((-0.8, 0.28 + k * 0.13, 0.7), (0.8, 0.35 + k * 0.13, 0.72), "metal", tag="metal", core="metal")
    for x in (-0.8, 0.7):
        m.box((x, 0, -0.65), (x + 0.1, 0.15, 0.65), "black", tag="metal", core="metal")
    out.append(Part("RoofAir", "Props", m, "roofthing", ((-0.9, 0, -0.7), (0.9, 1.3, 0.72)), whole=True))
    m = new()
    for x in (-0.95, 0.95):
        for z in (-0.95, 0.95):
            m.bar((x, 0, z), (x * 0.9, 1.9, z * 0.9), 0.12, "metal")
    for a, b in (((-0.95, 0.3, -0.95), (0.88, 1.7, -0.88)), ((0.95, 0.3, 0.95), (-0.88, 1.7, 0.88)), ((-0.95, 0.3, 0.95), (-0.88, 1.7, -0.88)), ((0.95, 0.3, -0.95), (0.88, 1.7, 0.88))):
        m.bar(a, b, 0.05, "metal")
    m.box((-1.15, 1.88, -1.15), (1.15, 2.0, 1.15), "wood", 0.01, tag="wood", core="wood")
    m.cylinder((0, 0), 1, 1.15, 2.0, 4.1, "wood", sides=20, tag="wood", core="wood")
    for y in (2.3, 2.95, 3.6):
        m.cylinder((0, 0), 1, 1.175, y, y + 0.06, "metal", sides=20, tag="wood", core="metal")
    rings = [[(r * math.cos(a), y, r * math.sin(a)) for a in np.linspace(0, 2 * math.pi, 16, endpoint=False)] for r, y in ((1.28, 4.1), (0.08, 4.85))]
    m.loft(rings, lambda i, j: "metal", tag="metal", core="metal")
    out.append(Part("RoofTank", "Props", m, "roofthing", ((-1.15, 0, -1.15), (1.15, 4.6, 1.15))))
    m = new()
    m.box((-1.4, 0, -1.4), (1.4, 2.5, 1.4), "concrete", core="concrete")
    m.box((-1.55, 2.5, -1.55), (1.55, 2.65, 1.55), "metal", 0.02, tag="metal", core="metal")
    m.box((-0.5, 0.05, 1.4), (0.5, 2.1, 1.44), "green", 0.01, tag="metal", core="metal")
    out.append(Part("RoofStairs", "Props", m, "roofthing", ((-1.4, 0, -1.4), (1.4, 2.65, 1.4))))
    return out


def street():
    regions = Regions("street")
    out = []

    def road(name, marks):
        m = Maker(regions)
        m.box((-2, -0.22, -2), (2, 0, 2), "wall", core="gravel")
        for lo, hi, what in marks:
            m.box((lo[0], -0.001, lo[1]), (hi[0], 0.004, hi[1]), what, core="gravel")
        out.append(Part(name, "Street", m, "ground", ((-2, -0.22, -2), (2, 0, 2)), {"mass": 1.15}))
    road("Road", [])
    road("RoadLine", [((-0.07, -1.2), (0.07, 1.2), "white")])
    road("RoadCenter", [((-0.2, -2), (-0.08, 2), "yellow"), ((0.08, -2), (0.2, 2), "yellow")])
    road("RoadCross", [((-1.75 + k, -1.6), (-1.25 + k, 1.6), "white") for k in range(4)])
    road("RoadHole", [((-0.42, -0.42), (0.42, 0.42), "manhole")])
    for name, side in (("Walk", ""), ("WalkKerb", "z"), ("WalkCorner", "xz")):
        m = Maker(regions)
        x1, z1 = 2 - 0.2 * ("x" in side), 2 - 0.2 * ("z" in side)
        m.box((-2, -0.1, -2), (x1, 0.15, z1), "trim", core="gravel")
        if "z" in side:
            m.box((-2, -0.22, z1), (2, 0.155, 2), "kerb", 0.02, core="kerb")
        if "x" in side:
            m.box((x1, -0.22, -2), (2, 0.155, z1), "kerb", 0.02, core="kerb")
        out.append(Part(name, "Street", m, "ground", ((-2, -0.22, -2), (2, 0.15, 2)), {"mass": 1.15}))
    m = Maker(regions)
    m.box((-2, -0.22, -2), (2, 0.13, 2), "core", core="soil")
    out.append(Part("Grass", "Street", m, "ground", ((-2, -0.22, -2), (2, 0.13, 2)), {"mass": 1.3}))
    return out


def ring(center, radius, axis, y, sides=8):
    return [(center[0] + radius * math.cos(a), y, center[1] + radius * math.sin(a)) for a in np.linspace(0, 2 * math.pi, sides, endpoint=False)]


def things():
    regions = Regions("props")
    out = []

    def new():
        return Maker(regions)

    def part(name, m, box, **more):
        out.append(Part(name, "Props", m, "thing", box, **more))
    m = new()  # a street lamp
    m.cylinder((0, 0), 1, 0.16, 0, 0.5, "green", sides=10, tag="metal", core="metal")
    m.loft([ring((0, 0), r, 1, y) for r, y in ((0.085, 0.5), (0.055, 5.6), (0.045, 6.2))], lambda i, j: "green", tag="metal", core="metal")
    m.bar((0, 6.1, 0), (0, 6.35, 1.5), 0.07, "green")
    m.box((-0.13, 6.26, 1.2), (0.13, 6.38, 1.95), "green", 0.03, tag="metal", core="metal")
    m.box((-0.1, 6.235, 1.3), (0.1, 6.262, 1.85), "headlight", tag="glass", core="white")
    part("Lamp", m, ((-0.16, 0, -0.16), (0.16, 6.3, 0.16)), whole=True)
    m = new()  # traffic lights
    m.cylinder((0, 0), 1, 0.09, 0, 5.4, "black", sides=10, tag="metal", core="metal")
    m.bar((0, 5.2, 0), (0, 5.3, 3.4), 0.1, "black")
    for z in (3.2, 0.14):
        y = 4.55 if z > 1 else 2.5
        m.box((-0.17, y, z), (0.17, y + 0.95, z + 0.2), "yellow", 0.03, tag="metal", core="metal")
        for k, c in enumerate(("green", "yellow", "taillight")):
            m.cylinder((0, y + 0.18 + k * 0.3), 2, 0.1, z + 0.2, z + 0.23, c, sides=12, tag="glass", core="white")
    part("Signal", m, ((-0.1, 0, -0.1), (0.1, 5.4, 0.1)), whole=True)
    m = new()  # a railing along the water
    for x in (-1.96, 0.0):
        m.bar((x, 0, 0), (x, 1.02, 0), 0.06, "black")
    m.box((-2, 1.0, -0.045), (2, 1.05, 0.045), "black", 0.01, tag="metal", core="metal")
    m.box((-2, 0.12, -0.02), (2, 0.16, 0.02), "black", tag="metal", core="metal")
    for k in range(24):
        x = -1.92 + k / 6
        m.box((x - 0.011, 0.16, -0.011), (x + 0.011, 1.0, 0.011), "black", tag="metal", core="metal")
    part("Rail", m, ((-2, 0, -0.05), (2, 1.05, 0.05)), whole=True)
    m = new()  # a hydrant
    m.loft([ring((0, 0), r, 1, y, 12) for r, y in ((0.17, 0), (0.17, 0.06), (0.12, 0.08), (0.12, 0.55), (0.15, 0.57), (0.14, 0.63), (0.09, 0.73), (0.03, 0.78))], lambda i, j: "red", core="metal")
    m.cylinder((0.42, 0), 0, 0.055, -0.2, 0.2, "red", sides=10, core="metal")
    m.cylinder((0, 0.42), 2, 0.07, 0.1, 0.2, "red", sides=10, core="metal")
    part("Hydrant", m, ((-0.18, 0, -0.18), (0.18, 0.78, 0.18)), whole=True)
    m = new()  # a bench
    for k in range(4):
        m.box((-0.95, 0.42, -0.2 + k * 0.115), (0.95, 0.46, -0.11 + k * 0.115), "wood", 0.008, tag="wood", core="wood")
    for k in range(3):
        m.box((-0.95, 0.56 + k * 0.14, -0.27), (0.95, 0.67 + k * 0.14, -0.235), "wood", 0.008, tag="wood", core="wood")
    for x in (-0.8, 0.0, 0.75):
        m.box((x, 0, -0.24), (x + 0.05, 0.42, 0.24), "black", tag="metal", core="metal")
        m.box((x, 0.42, -0.31), (x + 0.05, 0.98, -0.27), "black", tag="metal", core="metal")
    part("Bench", m, ((-0.95, 0, -0.3), (0.95, 0.95, 0.27)), whole=True)
    m = new()  # a bin
    m.cylinder((0, 0), 1, 0.27, 0.05, 0.85, "green", sides=16, tag="metal", core="metal")
    m.cylinder((0, 0), 1, 0.3, 0.85, 0.93, "black", sides=16, tag="metal", core="metal")
    part("Bin", m, ((-0.28, 0, -0.28), (0.28, 0.93, 0.28)), whole=True)
    m = new()  # a planter with a hedge
    m.box((-0.9, 0, -0.35), (0.9, 0.55, 0.35), "concrete", 0.03, core="concrete")
    m.box((-0.84, 0.55, -0.29), (0.84, 0.57, 0.29), "bark", core="bark")
    part("Planter", m, ((-0.9, 0, -0.35), (0.9, 0.55, 0.35)))
    m = new()  # a bus shelter
    for x in (-1.9, 1.82):
        for z in (-0.6, 0.55):
            m.box((x, 0, z), (x + 0.08, 2.45, z + 0.08), "metal", tag="metal", core="metal")
    m.box((-2.05, 2.45, -0.75), (2.05, 2.55, 0.85), "metal", 0.02, tag="metal", core="metal")
    m.box((-1.82, 0.25, -0.58), (1.82, 2.3, -0.55), "glass0", tag="glass", core="glass0")
    m.box((-1.4, 0.44, -0.45), (1.0, 0.5, -0.05), "wood", 0.01, tag="wood", core="wood")
    m.box((-1.2, 0, -0.3), (-1.12, 0.44, -0.2), "metal", tag="metal", core="metal")
    m.box((0.72, 0, -0.3), (0.8, 0.44, -0.2), "metal", tag="metal", core="metal")
    m.box((1.84, 0.5, -0.45), (1.9, 2.2, 0.5), "red", tag="metal", core="metal")
    part("Shelter", m, ((-1.95, 0, -0.65), (1.95, 2.55, 0.7)))
    m = new()  # a tree's trunk and boughs
    m.loft([ring((dx, dz), r, 1, y, 9) for r, y, dx, dz in ((0.24, 0, 0, 0), (0.17, 0.35, 0.01, 0), (0.14, 1.4, 0.04, 0.03), (0.12, 2.6, 0.0, 0.08), (0.09, 3.6, 0.05, 0.05), (0.04, 5.0, 0.0, 0.0))],
           lambda i, j: "bark", tag="wood", core="wood")
    for a, y, r in ((0.3, 2.5, 1.5), (2.2, 2.8, 1.4), (4.1, 2.6, 1.5), (5.3, 3.4, 1.1), (1.2, 3.6, 1.0)):
        m.bar((0.02, y, 0.05), (math.cos(a) * r, y + 1.25, math.sin(a) * r), 0.09, "bark", tag="wood", core="wood")
    part("Trunk", m, ((-0.17, 0, -0.17), (0.17, 4.2, 0.17)), whole=False)
    for name, kind in (("Car", "sedan"), ("Hatch", "hatch"), ("Van", "van")):
        m = new()
        length, width, height = car(m, kind)
        part(name, m, ((-width / 2, 0.12, -length / 2), (width / 2, height, length / 2)), whole=True)
    return out


def car(m, kind):
    """A car looking along +z: a body and a cabin, each through a row of outlines, with its wheels, lamps and plates."""
    if kind == "van":
        half, stations = 0.98, [(-2.5, 0.42, 0.9, 0.9), (-2.45, 0.3, 1.05, 0.97), (-1.2, 0.27, 1.08, 0.99), (0.6, 0.27, 1.08, 0.99), (1.5, 0.27, 1.06, 0.98), (2.15, 0.29, 0.98, 0.94), (2.45, 0.36, 0.82, 0.84), (2.52, 0.44, 0.7, 0.78)]
        cabin = [(-2.46, 0.93, 1.04, 2.0), (-2.4, 0.95, 1.04, 2.12), (0.7, 0.95, 1.06, 2.14), (1.15, 0.93, 1.05, 2.05), (2.0, 0.9, 0.98, 1.08)]
        wheels, glazed, height = (-1.55, 1.55), (2,), 2.14
    else:
        half = 0.9
        stations = [(-2.22, 0.42, 0.78, 0.76), (-2.15, 0.32, 0.88, 0.84), (-1.7, 0.26, 0.93, 0.895), (-0.6, 0.24, 0.93, 0.905), (0.7, 0.24, 0.92, 0.905), (1.45, 0.25, 0.86, 0.895), (1.98, 0.3, 0.77, 0.84), (2.2, 0.38, 0.66, 0.74), (2.25, 0.46, 0.58, 0.66)]
        if kind == "sedan":
            cabin = [(-1.72, 0.78, 0.92, 0.95), (-1.05, 0.76, 0.93, 1.4), (-0.3, 0.76, 0.93, 1.46), (0.25, 0.76, 0.92, 1.42), (1.12, 0.8, 0.9, 0.93)]
        else:
            cabin = [(-2.05, 0.78, 0.9, 1.0), (-1.75, 0.76, 0.92, 1.42), (-0.4, 0.76, 0.93, 1.5), (0.3, 0.76, 0.92, 1.45), (1.18, 0.8, 0.9, 0.93)]
        wheels, glazed, height = (-1.36, 1.36), (1, 2), 1.48

    def body(z, y0, y1, w):
        r = min(0.12, (y1 - y0) * 0.3)
        mid = y0 + (y1 - y0) * 0.62
        o = [(-w + r, y0), (w - r, y0), (w - 0.02, y0 + r), (w, mid), (w - 0.03, y1 - r * 0.6), (w - r, y1),
             (-w + r, y1), (-w + 0.03, y1 - r * 0.6), (-w, mid), (-w + 0.02, y0 + r)]
        return [(x, y, z) for x, y in o]
    m.loft([body(*s) for s in stations], lambda i, j: "black" if j == 0 else "wall", tag="body", core="core")

    def top(z, w, y0, y1):
        h = y1 - y0
        lean = 0.16 * min(h / 0.5, 1)
        r = min(0.1, h * 0.35)
        o = [(-w, y0), (w, y0), (w - lean * 0.85, y1 - r), (w - lean - r * 0.7, y1), (-w + lean + r * 0.7, y1), (-w + lean * 0.85, y1 - r)]
        return [(x, y, z) for x, y in o]
    m.loft([top(*s) for s in cabin], lambda i, j: "wall", tag="body", core="fabric")
    # The windows: thin panes on the cabin's sides, a little proud of them.
    for i in range(len(cabin) - 1):
        a, b = np.array(top(*cabin[i])), np.array(top(*cabin[i + 1]))
        first, last = i == 0, i == len(cabin) - 2
        if first or last:  # front and back: across the slope
            q = [a[4], a[3], b[3], b[4]] if first else [a[4], a[3], b[3], b[4]]
            q = [np.array(q[0]) * [1, 1, 1], q[1], q[2], q[3]]
            if kind == "van" and first:
                q = [np.array((-0.62, 1.3, -2.46)), np.array((0.62, 1.3, -2.46)), np.array((0.62, 1.85, -2.45)), np.array((-0.62, 1.85, -2.45))]
            pane(m, q, 0.1 if not (kind == "van" and first) else 0.0)
        if (i in glazed) or (kind == "van" and last) or (kind != "van" and (first or last)):
            for s0, s1 in ((1, 2), (0, 5)):
                pane(m, [a[s0], a[s1], b[s1], b[s0]], 0.13 if not (first or last) else 0.2)
    for z in wheels:
        for side in (-1, 1):
            x = side * (half - 0.2)
            m.cylinder((0.33, z), 0, 0.385, min(x, side * (half + 0.004)), max(x, side * (half + 0.004)), "black", sides=20, tag="body", core="black")
            a, b = side * (half - 0.2), side * (half + 0.02)
            m.cylinder((0.32, z), 0, 0.32, min(a, b), max(a, b), "rubber", sides=20, tag=f"wheel{z}{side}", core="rubber", ends="rim", fit_ends=True)
    front, back = stations[-1], stations[0]
    for side in (-1, 1):
        x = side * front[3] * 0.74
        y = front[1] + (front[2] - front[1]) * 0.72 + (0.1 if kind != "van" else 0.12)
        m.box((x - 0.17, y - 0.08, front[0] - 0.2), (x + 0.17, y + 0.05, front[0] - 0.005), "headlight", 0.03, tag="glass", core="white")
        x = side * back[3] * 0.82
        y = back[1] + (back[2] - back[1]) * 0.75
        m.box((x - 0.13, y - 0.09, back[0] - 0.012), (x + 0.13, y + 0.09, back[0] + 0.15), "taillight", 0.02, tag="glass", core="white")
        z = cabin[-1][0] - 0.25
        m.box((side * half - 0.02 * (side > 0) - 0.12 * (side < 0), 0.92, z - 0.1), (side * half + 0.12 * (side > 0) + 0.02 * (side < 0), 1.06, z), "wall", 0.02, tag="body", core="black")
        for zz in ((-0.42, 0.35) if kind != "van" else (0.4,)):
            m.box((side * half - 0.01, 0.76, zz - 0.09), (side * half + 0.02, 0.79, zz + 0.09), "metal", 0.004, tag="body", core="metal")
    m.box((-0.5, front[1] + 0.02, front[0] - 0.05), (0.5, front[1] + 0.13, front[0] + 0.012), "black", 0.01, tag="body", core="black")
    m.box((-0.26, back[1] + 0.05, back[0] - 0.014), (0.26, back[1] + 0.16, back[0] + 0.05), "white", tag="body", core="black")
    return stations[-1][0] - stations[0][0], half * 2, height


def pane(m, corners, inset):
    q = np.array(corners, float)
    c = q.mean(0)
    q = c + (q - c) * (1 - inset)
    n = np.cross(q[1] - q[0], q[2] - q[0])
    n /= np.linalg.norm(n)
    if np.dot(n, c - np.array([0, 0.9, 0])) < 0:
        n = -n
    a, b = q + n * 0.008, q - n * 0.02
    faces = [m.face(a if np.dot(np.cross(a[1] - a[0], a[2] - a[0]), n) > 0 else a[::-1], "glass0")]
    faces.append(m.face(b if np.dot(np.cross(b[1] - b[0], b[2] - b[0]), n) < 0 else b[::-1], "glass0"))
    for i in range(4):
        j = (i + 1) % 4
        s = np.array([a[i], a[j], b[j], b[i]])
        w = np.cross(s[1] - s[0], s[2] - s[0])
        faces.append(m.face(s if np.dot(w, s.mean(0) - c) > 0 else s[::-1], "black"))
    m.add(faces, tag="glass", core="glass0")


def foliage(name, seed, center, radii, cards, size):
    """Leaves: cards facing every way through a crown, lit as if it were round."""
    from shapes import Face, Solid
    rng = np.random.default_rng(seed)
    m = Maker(Regions("props"))
    c = np.array(center, float)
    for i in range(cards):
        d = rng.normal(size=3)
        d /= np.linalg.norm(d)
        at = c + d * np.array(radii) * rng.uniform(0.35, 0.92)
        n = d * 0.6 + rng.normal(size=3) * 0.6
        n /= np.linalg.norm(n)
        s = np.cross(n, rng.normal(size=3))
        s /= np.linalg.norm(s)
        t = np.cross(n, s)
        w = size * rng.uniform(0.7, 1.15)
        p = np.array([at - s * w - t * w, at + s * w - t * w, at + s * w + t * w, at - s * w + t * w])
        normals = (p - c) / np.array(radii) + np.array([0, 0.35, 0])
        normals /= np.linalg.norm(normals, axis=1, keepdims=True)
        m.solids.append(Solid([Face(p, normals, np.array([[0, 1], [1, 1], [1, 0], [0, 0]], float))], "leaf", "wall", True))
    return Part(name, "Leaves", m, "leaves", None, {"leaf": max(radii) * 0.85})


def parts():
    out = []
    for style in ("Brick", "Stone", "Plaster", "Office"):
        out += facade(style)
    out += insides() + roofs() + street() + things()
    out.append(foliage("Crown0", 1, (0, 5.0, 0), (2.1, 1.75, 2.1), 78, 0.62))
    out.append(foliage("Crown1", 2, (0, 4.9, 0), (1.8, 2.2, 1.8), 72, 0.62))
    out.append(foliage("Hedge", 3, (0, 0.85, 0), (0.95, 0.36, 0.42), 46, 0.26))
    return out
