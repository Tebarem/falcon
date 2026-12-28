"""Where the city's parts stand: four by four blocks with streets round them, on a grid of 4 m cells."""
import math

import numpy as np

from kit import BAY, GROUND, STOREY, THICK

BLOCKS, BLOCK, ROAD = 4, 12, 3  # blocks a side; cells a block (its pavement with it); cells a road is wide
CELLS = BLOCKS * (BLOCK + ROAD) + ROAD
EDGE = CELLS * BAY / 2
KERB = 0.15

# Lots within a block's 10 x 10 inner cells: x, z, width, depth.
LOTS = [
    [(0, 0, 5, 4), (6, 0, 4, 4), (0, 5, 4, 5), (5, 5, 5, 5)],
    [(0, 0, 4, 6), (5, 0, 5, 5), (0, 7, 6, 3), (7, 6, 3, 4)],
    [(0, 0, 6, 6), (7, 0, 3, 6), (0, 7, 10, 3)],
    [(0, 0, 10, 4), (0, 5, 4, 5), (5, 5, 5, 5)],
    [(0, 0, 3, 10), (4, 0, 6, 5), (4, 6, 6, 4)],
]
PLAN = [[1, 3, 0, 4],
        [0, 2, -1, 1],
        [4, 0, 2, 3],
        [3, 1, 4, 0]]  # (-1: the park)


def turned(yaw):
    c, s = math.cos(yaw), math.sin(yaw)
    return ((c, 0, s), (0, 1, 0), (-s, 0, c))


class City:
    def __init__(self, seed=5):
        self.rng = np.random.default_rng(seed)
        self.placed = []  # (part, name, at, yaw)
        self.count = {}
        self.buildings = 0

    def put(self, part, x, y, z, yaw=0.0, name=None):
        n = self.count[part] = self.count.get(part, 0) + 1
        self.placed.append((part, name or f"{part} {n}", (x, y, z), yaw))

    def pick(self, *names):
        return names[int(self.rng.integers(len(names)))]

    def make(self):
        self.streets()
        for bx in range(BLOCKS):
            for bz in range(BLOCKS):
                self.block(bx, bz, PLAN[bz][bx])
        self.street_things()
        self.shore()
        return self.placed

    @staticmethod
    def at(i):
        """A cell's middle."""
        return -EDGE + (i + 0.5) * BAY

    def streets(self):
        step = BLOCK + ROAD
        for i in range(CELLS):
            for j in range(CELLS):
                a, b = i % step, j % step
                if a >= ROAD and b >= ROAD:
                    continue
                x, z = self.at(i), self.at(j)
                if a < ROAD and b < ROAD:
                    self.put("RoadHole" if a == b == 1 else "Road", x, 0, z)
                    continue
                along, across, yaw = (b, a, 0.0) if a < ROAD else (a, b, math.pi / 2)
                if along in (ROAD, step - 1):
                    part = "RoadCross"
                elif across == 1:
                    part = "RoadCenter"
                else:
                    part = "RoadHole" if self.rng.random() < 0.05 else "Road"
                self.put(part, x, 0, z, yaw)

    def block(self, bx, bz, plan):
        i0, j0 = ROAD + bx * (BLOCK + ROAD), ROAD + bz * (BLOCK + ROAD)
        last = BLOCK - 1
        # The pavement round it: kerbs outward.
        for a in range(BLOCK):
            for b in range(BLOCK):
                if 0 < a < last and 0 < b < last:
                    continue
                x, z = self.at(i0 + a), self.at(j0 + b)
                sides = [(0, 1) if b == last else None, (1, 0) if a == last else None, (0, -1) if b == 0 else None, (-1, 0) if a == 0 else None]
                yaws = [k * math.pi / 2 for k in range(4) if sides[k]]
                if len(yaws) == 2:  # (a corner's kerbs are along +x and +z)
                    k = [k for k in range(4) if sides[k] and sides[(k + 1) % 4]][0]
                    self.put("WalkCorner", x, 0, z, k * math.pi / 2)
                else:
                    self.put("WalkKerb", x, 0, z, yaws[0])
        free = np.ones((10, 10), bool)
        if plan >= 0:
            middle = (BLOCKS - 1) / 2
            near = 1 - max(abs(bx - middle), abs(bz - middle)) / middle
            for lot in LOTS[plan]:
                a, b, w, d = lot
                free[a:a + w, b:b + d] = False
                tall = 3 + near * 5 + self.rng.uniform(0, 3.4) + (3 if w * d >= 30 and near > 0.3 else 0)
                self.building(i0 + 1 + a, j0 + 1 + b, w, d, int(tall))
        for a in range(10):
            for b in range(10):
                if free[a, b]:
                    x, z = self.at(i0 + 1 + a), self.at(j0 + 1 + b)
                    path = plan < 0 and (a in (4, 5) or b in (4, 5))
                    turn = int(self.rng.integers(4)) * math.pi / 2
                    self.put("Walk" if plan >= 0 or path else "Grass", x, 0, z, turn if plan >= 0 or path else 0)
                    if plan < 0 and not path and self.rng.random() < 0.42:
                        self.tree(x + self.rng.uniform(-1, 1), 0.13, z + self.rng.uniform(-1, 1))
                    elif plan < 0 and path and (a in (3, 6) or b in (2, 7)):
                        self.put("Bench", x, KERB, z + 1.2, math.pi)
                    elif plan >= 0 and self.rng.random() < 0.14:
                        self.put("Bin", x + 0.6, KERB, z + 0.4, self.rng.uniform(0, 6))

    def tree(self, x, y, z):
        yaw = self.rng.uniform(0, 2 * math.pi)
        self.put("Trunk", x, y, z, yaw)
        n = self.count["Trunk"]
        self.put(self.pick("Crown0", "Crown1"), x, y, z, yaw, f"Crown {n}")

    def building(self, i, j, w, d, floors):
        rng, b = self.rng, self.buildings
        self.buildings += 1
        style = ("Brick", "Stone", "Plaster", "Brick", "Office")[int(rng.integers(5))] if floors < 9 else self.pick("Office", "Office", "Stone", "Plaster")
        x0, z0 = -EDGE + i * BAY, -EDGE + j * BAY
        x1, z1 = x0 + w * BAY, z0 + d * BAY
        looks = {"Brick": 5, "Stone": 4, "Plaster": 5, "Office": 3}[style]
        first = [int(v) for v in rng.integers(looks, size=4)]
        furnished = ("SlabDesks", "SlabDesks", "SlabStore", "SlabPlain") if style == "Office" else ("SlabHome", "SlabBed", "SlabPlain", "SlabHome")

        def name(part, f, x, z, side=0):
            return f"{part} b{b} f{f} x{x} z{z} s{side}"

        def level(f):
            return KERB + (0 if f == 0 else GROUND + (f - 1) * STOREY)
        for x in range(w):
            for z in range(d):
                self.put("SlabStore" if (x + z) % 3 == 0 else "SlabPlain", x0 + (x + 0.5) * BAY, KERB, z0 + (z + 0.5) * BAY, 0, f"Ground b{b} x{x} z{z}")
        for f in range(floors):
            y, top = level(f), level(f + 1)
            for x in range(w):
                for z in range(d):
                    part = "Roof" if f == floors - 1 else furnished[int(rng.integers(4))]
                    self.put(part, x0 + (x + 0.5) * BAY, top, z0 + (z + 0.5) * BAY, int(rng.integers(4)) * math.pi / 2, name(part, f, x, z))
            for x in range(2, w, 2):
                for z in range(2, d, 2):
                    part = "ColumnLow" if f == 0 else "Column"
                    self.put(part, x0 + x * BAY, y, z0 + z * BAY, 0, name(part, f, x, z))
            for x, cx in ((0, x0 - THICK / 2), (w, x1 + THICK / 2)):
                for z, cz in ((0, z0 - THICK / 2), (d, z1 + THICK / 2)):
                    part = f"{style}_Corner" + ("Low" if f == 0 else "")
                    self.put(part, cx, y, cz, 0, name(part, f, x, z))
            # The sides: 0 to +z, 1 to +x, 2 to -z, 3 to -x.
            for side in range(4):
                count = w if side in (0, 2) else d
                door = count // 2
                for k in range(count):
                    if f == 0:
                        street = (side == 0 and j + d == self.inner(j) + 10) or (side == 1 and i + w == self.inner(i) + 10) or (side == 2 and j == self.inner(j)) or (side == 3 and i == self.inner(i))
                        part = "Back" if not street else "Door" if k == door else f"Shop{(k + b + side) % 4}"
                    elif style == "Brick":
                        kind = (first[side] + k) % 5
                        kind = 3 if (first[side] % 3 == 0 and k == door) else 0 if kind == 3 else kind
                        part = "Pair" if (k + first[1]) % 4 == 1 else f"Window{kind}"
                        if part != "Window3" and rng.random() < 0.3:
                            part = f"Window{int(rng.choice([0, 1, 2, 4]))}"
                    else:
                        part = f"Window{(first[side] + k * (2 if style == 'Stone' else 1) + (f if style == 'Office' else 0)) % looks}"
                        if rng.random() < 0.2:
                            part = f"Window{int(rng.integers(looks))}"
                        if style != "Office" and side in (1, 3) and k == 0 and first[2] % 2:
                            part = "Blank"
                    at = {0: (x0 + (k + 0.5) * BAY, z1 + THICK), 1: (x1 + THICK, z0 + (k + 0.5) * BAY), 2: (x0 + (k + 0.5) * BAY, z0 - THICK), 3: (x0 - THICK, z0 + (k + 0.5) * BAY)}[side]
                    grid = {0: (k, d - 1), 1: (w - 1, k), 2: (k, 0), 3: (0, k)}[side]
                    self.put(f"{style}_{part}", at[0], y, at[1], side * math.pi / 2, name(f"{style}_{part}", f, *grid, side))
                    if f == floors - 1:
                        self.put(f"{style}_Parapet", at[0], top, at[1], side * math.pi / 2, name(f"{style}_Parapet", floors, *grid, side))
        top = level(floors)
        for x in range(1, w - 1):
            for z in range(1, d - 1):
                r = rng.random()
                part = "RoofStairs" if (x, z) == (1, 1) else "RoofTank" if r < 0.1 and style in ("Brick", "Stone") else "RoofAir" if r < 0.42 else None
                if part:
                    self.put(part, x0 + (x + 0.5) * BAY, top, z0 + (z + 0.5) * BAY, int(rng.integers(4)) * math.pi / 2, name(part, floors, x, z))

    @staticmethod
    def inner(i):
        """The first inner cell of the block a cell is in."""
        step = BLOCK + ROAD
        return (i // step) * step + ROAD + 1

    def shore(self):
        """Pavement round it all, with a railing at the water."""
        for k in range(-1, CELLS + 1):
            for side in range(4):
                if k == CELLS:
                    continue  # (each corner once)
                along, out = self.at(k), EDGE + BAY / 2
                x, z = ((along, out), (out, -along), (-along, -out), (-out, along))[side]
                yaw = side * math.pi / 2
                corner = k == -1
                self.put("Walk" if corner else "WalkKerb", x, 0, z, yaw + math.pi)
                a, b = ((0, 1.7), (1.7, 0), (0, -1.7), (-1.7, 0))[side]
                self.put("Rail", x + a, KERB, z + b, yaw)
                if corner:
                    a, b = ((-1.7, 0), (0, 1.7), (1.7, 0), (0, -1.7))[side]
                    self.put("Rail", x + a, KERB, z + b, yaw + math.pi / 2)
                elif k % 5 == 2:
                    self.put("Lamp", x - 0.6 * a, KERB, z - 0.6 * b, yaw + math.pi)
                elif k % 5 == 4 and self.rng.random() < 0.7:
                    self.put("Bench", x + 0.2 * a, KERB, z + 0.2 * b, yaw)
                elif k % 5 == 0:
                    self.tree(x, KERB - 0.02, z)

    def street_things(self):
        rng, step = self.rng, BLOCK + ROAD
        for road in range(BLOCKS + 1):
            for block in range(BLOCKS):
                for turn in (0, 1):  # along z, along x
                    start = ROAD + block * step

                    def put(part, across, along, yaw, y=0.0, name=None):
                        """`across` metres from the road's middle, `along` in cells within the block."""
                        a, b = self.at(road * step + 1) + across, -EDGE + (start + along) * BAY
                        x, z = (a, b) if turn == 0 else (b, a)
                        self.put(part, x, y, z, yaw if turn == 0 else math.pi / 2 - yaw, name)
                        return x, z
                    for side in (-1, 1):
                        if (road == 0 and side < 0) or (road == BLOCKS and side > 0):
                            continue  # (no block there)
                        # Parked cars, and those on their way.
                        for k in range(6):
                            if rng.random() < 0.62:
                                put(self.pick("Car", "Car", "Hatch", "Hatch", "Van"), side * 4.85, 1.7 + k * 1.72 + rng.uniform(-0.08, 0.08), (0 if side > 0 else math.pi) + rng.uniform(-0.03, 0.03))
                        # The pavement's edge, from 6 m out: lamps, trees, the rest between them.
                        face = -math.pi / 2 if side > 0 else math.pi / 2
                        for k in (1.5, 6, 10.5):
                            put("Lamp", side * 6.75, k, face, KERB)
                        for k in (2.6, 3.75, 4.9, 7.1, 8.25, 9.4):
                            r = rng.random()
                            if r < 0.55:
                                x, z = put("Trunk", side * 7.0, k, rng.uniform(0, 6), KERB)
                                self.put(self.pick("Crown0", "Crown1"), x, KERB, z, rng.uniform(0, 6), f"Crown {self.count['Trunk']}")
                            elif r < 0.68:
                                put("Bench", side * 7.1, k, face + math.pi, KERB)
                            elif r < 0.8:
                                x, z = put("Planter", side * 7.0, k, math.pi / 2, KERB)
                                self.put("Hedge", x, KERB - 0.13, z, math.pi / 2 if turn == 0 else 0, f"Hedge {self.count['Planter']}")
                            elif r < 0.9:
                                put("Bin", side * 6.8, k, 0, KERB)
                        put("Hydrant", side * 6.7, 5.5, face, KERB)
                        if rng.random() < 0.25:
                            put("Shelter", side * 7.3, 9.0, face, KERB)
                    for side in (-1, 1):
                        if rng.random() < 0.55:
                            put(self.pick("Car", "Hatch", "Van"), side * 1.7, rng.uniform(2, 10), 0 if side > 0 else math.pi)
        # Traffic lights where streets cross.
        for bx in range(BLOCKS):
            for bz in range(BLOCKS):
                for sx in (0, 1):
                    for sz in (0, 1):
                        if (bx + sx) in (0, BLOCKS) or (bz + sz) in (0, BLOCKS) or sx == sz:
                            continue
                        x = -EDGE + (ROAD + bx * step + (BLOCK if sx else 0)) * BAY + (-0.75 if sx else 0.75)
                        z = -EDGE + (ROAD + bz * step + (BLOCK if sz else 0)) * BAY + (-0.75 if sz else 0.75)
                        self.put("Signal", x, KERB, z, 0 if sz else math.pi)
