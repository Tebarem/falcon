"""The city's texture sheets: one material for everything a kind of building is made of, so that each of its
panels, and each piece of one, is a single mesh.

A sheet is four quarters. Three hold a surface of 4 x 4 m that repeats (a wall, its stone, what is inside it), the
fourth sixteen cells for the rest: frames, doors, glass, signs. The surfaces are the engine's own CC0 materials
(content/library). `Regions` says where things are, for the meshes (shapes.py).
"""
import os

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
LIBRARY = os.path.join(HERE, "..", "..", "..", "..", "content", "library")
METRES = 4.0  # a quarter's

# Quarters by name, then cells by name: (column, row) of the fourth quarter's 4 x 4.
QUARTERS = {"wall": (0, 0), "trim": (1, 0), "core": (0, 1)}
CELLS = {
    "facade": ["frame", "metal", "door", "awning", "glass0", "glass1", "glass2", "glass3",
               "glass4", "glass5", "signs", "", "roof", "white", "", ""],
    "inside": ["red", "blue", "green", "oak", "dark", "white", "black", "screen",
               "ceiling", "lamp", "books", "card", "steel", "carpet", "plant", "metal"],
    "street": ["white", "yellow", "kerb", "metal", "manhole", "grate", "gravel", "soil",
               "black", "", "", "", "", "", "", ""],
    "props": ["rubber", "rim", "headlight", "taillight", "glass0", "metal", "plate", "wood",
              "red", "green", "yellow", "black", "white", "concrete", "fabric", "bark"],
}
SIGNS = ["LUNA CAFE", "CORNER BOOKS", "DAILY BREAD", "NORTH & PINE", "IRON DRUM", "PIXEL REPAIR", "FLORA", "HARBOR MARKET"]


class Regions:
    """Where on a sheet a surface is, as texture coordinates."""

    def __init__(self, kind):
        self.cells = {name: (i % 4, i // 4) for i, name in enumerate(CELLS[kind]) if name}
        self.pad = 16 / 4096  # (each region runs on round its edge, so that far ones don't bleed into each other)

    def box(self, name):
        """(u0, v0, u1, v1), v downwards as in the image."""
        if name.startswith("sign") and name != "signs":
            i = int(name[4:])
            u, v = 0.5 + 0.25, 0.5 + 0.25 + i * 0.25 / 8
            return u + 0.002, v + 0.002, u + 0.248, v + 0.25 / 8 - 0.002
        if name in QUARTERS:
            c, r = QUARTERS[name]
            return c * 0.5 + self.pad, r * 0.5 + self.pad, (c + 1) * 0.5 - self.pad, (r + 1) * 0.5 - self.pad
        c, r = self.cells[name]
        u, v = 0.5 + c * 0.125, 0.5 + r * 0.125
        return u + self.pad / 2, v + self.pad / 2, u + 0.125 - self.pad / 2, v + 0.125 - self.pad / 2


def linear(c):
    return np.asarray(c, np.float32)


class Sheet:
    def __init__(self, kind, size=4096):
        self.kind, self.n = kind, size
        self.regions = Regions(kind)
        self.color = np.full((size, size, 3), 0.5, np.float32)  # as the eye sees it (sRGB)
        self.normal = np.zeros((size, size, 3), np.float32)
        self.normal[...] = (0.5, 0.5, 1)
        self.arm = np.zeros((size, size, 3), np.float32)
        self.arm[...] = (1, 0.8, 0)

    def rect(self, name):
        half, cell = self.n // 2, self.n // 8
        if name in QUARTERS:
            c, r = QUARTERS[name]
            return c * half, r * half, half
        c, r = self.regions.cells[name]
        return half + c * cell, half + r * cell, cell

    def tile(self, region, source, metres, tint=(1, 1, 1), rough=(0.0, 1.0), turn=False, gain=1.0):
        """A library material over a region: `metres` one repeat of it covers, made to fit a whole number of times."""
        x, y, w = self.rect(region)
        pad = 16 * self.n // 4096 // (1 if region in QUARTERS else 2)
        inner = w - 2 * pad
        span = METRES if region in QUARTERS else 1.0
        times = max(round(span / metres), 1)
        folder = os.path.join(LIBRARY, source.split("/")[0], "Textures", source.split("/")[1])
        for name, into in (("color", self.color), ("normal", self.normal), ("arm", self.arm)):
            im = Image.open(os.path.join(folder, name + ".jpg")).convert("RGB")
            if region not in QUARTERS and metres > span:  # (a part of it)
                k = int(im.width * span / metres)
                im = im.crop((0, 0, k, k))
            each = inner // times
            a = np.asarray(im.resize((each, each), Image.LANCZOS), np.float32) / 255
            a = np.tile(a, (times + 1, times + 1, 1))[:inner, :inner]
            if turn:
                a = a.transpose(1, 0, 2)
                if name == "normal":
                    a = a[..., [1, 0, 2]]
            if name == "color":
                a = np.clip(((a - a.mean((0, 1))) * gain + a.mean((0, 1))) * linear(tint), 0, 1)
            if name == "arm":
                a = np.stack([a[..., 0], rough[0] + (rough[1] - rough[0]) * a[..., 1], a[..., 2]], -1)
            into[y:y + w, x:x + w] = np.pad(a, ((pad, w - inner - pad), (pad, w - inner - pad), (0, 0)), "wrap")

    def joints(self, region, metres, width=0.012):
        """Paving: a joint every so many metres."""
        x, y, w = self.rect(region)
        at = (np.arange(w) - 16) / (w - 32) * METRES
        off = np.abs((at + metres / 2) % metres - metres / 2)
        a, b = np.meshgrid(off, off)
        deep = np.clip(1 - np.minimum(a, b) / width, 0, 1)[..., None]
        self.color[y:y + w, x:x + w] *= 1 - 0.55 * deep
        self.arm[y:y + w, x:x + w, :1] *= 1 - 0.6 * deep
        rng = np.random.default_rng(5)  # (no two slabs quite alike)
        n = round(METRES / metres)
        slab = np.clip(((at % METRES) / metres).astype(int), 0, n - 1)
        self.color[y:y + w, x:x + w] *= rng.uniform(0.9, 1.06, (n, n))[slab][:, slab][..., None]

    def fill(self, region, color, rough, metal=0.0, grain=0.03, seed=0):
        x, y, w = self.rect(region)
        rng = np.random.default_rng(seed + len(region) * 7)
        spots = np.asarray(Image.fromarray((rng.random((w // 16, w // 16)) * 255).astype(np.uint8)).resize((w, w), Image.BICUBIC), np.float32) / 255
        fine = rng.random((w, w))
        shade = 1 + grain * (spots * 1.4 + fine * 0.6 - 1)
        self.color[y:y + w, x:x + w] = np.clip(linear(color) * shade[..., None], 0, 1)
        self.arm[y:y + w, x:x + w] = (1, 0, metal)
        self.arm[y:y + w, x:x + w, 1] = np.clip(rough + (spots - 0.5) * grain * 2, 0.03, 1)

    def paint(self, region, draw, rough=0.6, metal=0.0):
        """`draw(image, pen, width)`: a picture for a cell."""
        x, y, w = self.rect(region)
        im = Image.fromarray((self.color[y:y + w, x:x + w] * 255).astype(np.uint8))
        draw(im, ImageDraw.Draw(im), w)
        self.color[y:y + w, x:x + w] = np.asarray(im, np.float32) / 255
        if rough is not None:
            self.arm[y:y + w, x:x + w] = (1, rough, metal)

    def glass(self, region, seed, look, sky=0.04):
        """A window as the street sees it: a dim room behind, with curtains, blinds or a lamp, and the sky on it."""
        x, y, w = self.rect(region)
        rng = np.random.default_rng(seed)
        im = Image.new("RGB", (w, w))
        pen = ImageDraw.Draw(im)
        for row in range(w):  # the room, lighter at its ceiling
            k = 1 - row / w
            pen.line((0, row, w, row), tuple(int(v * (0.35 + 0.65 * k)) for v in (66, 76, 86)))
        for _ in range(5):  # things in it
            a, b = rng.integers(0, w * 3 // 4), rng.integers(w // 3, w)
            c = int(rng.integers(22, 60))
            pen.rectangle((a, b, a + int(rng.integers(w // 10, w // 3)), w), (c, int(c * 0.95), int(c * 0.88)))
        im = im.filter(ImageFilter.GaussianBlur(w / 90))
        pen = ImageDraw.Draw(im)
        if look == "curtains":
            for side in (0, 1):
                for i in range(int(w * 0.24)):
                    k = 0.78 + 0.22 * np.sin(i / w * 95 + seed)
                    col = i if side == 0 else w - 1 - i
                    pen.line((col, 0, col, w), tuple(int(v * k) for v in (168, 156, 134)))
        elif look == "blinds":
            for row in range(0, int(w * 0.55), max(w // 32, 2)):
                pen.rectangle((0, row, w, row + max(w // 32, 2) - 3), (172, 168, 158))
        elif look == "drawn":
            for i in range(w):
                k = 0.72 + 0.2 * np.sin(i / w * 70)
                pen.line((i, 0, i, w), tuple(int(v * k) for v in (150, 140, 124)))
        elif look == "lamp":
            glow = Image.new("RGB", (w, w))
            ImageDraw.Draw(glow).ellipse((w * 0.3, w * 0.12, w * 0.7, w * 0.4), (255, 205, 130))
            glow = glow.filter(ImageFilter.GaussianBlur(w / 9))
            im = Image.fromarray(np.clip(np.asarray(im, np.int32) + np.asarray(glow, np.int32), 0, 255).astype(np.uint8))
        a = np.asarray(im, np.float32) / 255
        self.color[y:y + w, x:x + w] = a
        a = np.clip(a + np.array((0.55, 0.85, 1.1), np.float32) * sky * np.linspace(1.3, 0.7, w, dtype=np.float32)[:, None, None], 0, 1)
        self.color[y:y + w, x:x + w] = a
        self.arm[y:y + w, x:x + w] = (1, 0.07, 0.08)
        if look in ("curtains", "blinds", "drawn"):
            pale = a.mean(-1) > 0.36
            self.arm[y:y + w, x:x + w][pale] = (1, 0.1, 0.1)

    def signs(self):
        x, y = self.n * 3 // 4, self.n * 3 // 4
        w, h = self.n // 4, self.n // 32
        back = [(24, 58, 50), (92, 26, 24), (196, 148, 66), (28, 36, 60), (34, 32, 31), (38, 84, 128), (222, 214, 198), (150, 62, 30)]
        ink = [(240, 226, 190), (244, 232, 214), (52, 30, 18), (228, 228, 222), (214, 170, 92), (240, 246, 250), (44, 82, 48), (250, 236, 208)]
        fonts = ["georgiab.ttf", "georgiab.ttf", "arialbd.ttf", "bahnschrift.ttf", "impact.ttf", "segoeuib.ttf", "georgiab.ttf", "arialbd.ttf"]
        for i, text in enumerate(SIGNS):
            im = Image.new("RGB", (w, h), back[i])
            pen = ImageDraw.Draw(im)
            pen.rectangle((5, 5, w - 6, h - 6), outline=ink[i], width=2)
            try:
                font = ImageFont.truetype(fonts[i], int(h * 0.62))
            except OSError:
                font = ImageFont.load_default(int(h * 0.62))
            pen.text((w / 2, h / 2), text, ink[i], font=font, anchor="mm")
            self.color[y + i * h:y + (i + 1) * h, x:x + w] = np.asarray(im, np.float32) / 255
            self.arm[y + i * h:y + (i + 1) * h, x:x + w] = (1, 0.45, 0)

    def save(self, folder, name):
        os.makedirs(folder, exist_ok=True)
        for kind, a, size in (("color", self.color, self.n), ("normal", self.normal, self.n // 2), ("arm", self.arm, self.n // 2)):
            im = Image.fromarray((np.clip(a, 0, 1) * 255 + 0.5).astype(np.uint8))
            if size != self.n:
                im = im.resize((size, size), Image.BOX)
            im.save(os.path.join(folder, f"{name}_{kind}.jpg"), quality=82 if kind == "color" else 72, subsampling=0 if kind != "color" else 2)


def facade(folder, name, wall, trim, core, frame, metal, door, awning, seed, sky=0.04):
    s = Sheet("facade")
    s.tile("wall", *wall[:2], **wall[2])
    s.tile("trim", *trim[:2], **trim[2])
    s.tile("core", *core[:2], **core[2])
    s.fill("frame", frame, 0.45)
    s.fill("metal", metal, 0.42, 0.85, 0.08)
    s.tile("door", "Wood/Dark Wood", 1.0, door)
    s.fill("awning", awning, 0.85)
    s.paint("awning", lambda im, pen, w: [pen.rectangle((i * w // 8, 0, (i + 1) * w // 8 - 1, w), (226, 220, 206)) for i in range(0, 8, 2)], 0.85)
    for i, look in enumerate(("clear", "curtains", "blinds", "lamp", "drawn", "clear")):
        s.glass(f"glass{i}", seed * 10 + i, look, sky)
    s.tile("roof", "Ground/Asphalt 02", 1.0, (0.62, 0.62, 0.64))
    s.fill("white", (0.8, 0.79, 0.76), 0.6)
    s.signs()
    s.save(folder, name)


def make(folder):
    concrete = ("Concrete/Concrete Wall 008", 2.0, {"tint": (1.0, 0.99, 1.08)})
    facade(folder, "Brick", ("Brick/Red Brick 03", 1.0, {"tint": (1.12, 1.0, 0.95), "rough": (0.35, 1)}),
           ("Plaster/Grey Plaster", 2.0, {"tint": (1.38, 1.38, 1.46)}), concrete,
           (0.2, 0.24, 0.22), (0.16, 0.16, 0.17), (1.1, 1.0, 0.95), (0.5, 0.09, 0.08), 1)
    facade(folder, "Stone", ("Brick/Sandstone Blocks 05", 4.0, {"tint": (1.06, 1.05, 1.05)}),
           ("Plaster/Plastered Wall", 2.0, {"tint": (1.08, 1.06, 1.02)}), concrete,
           (0.86, 0.84, 0.79), (0.1, 0.12, 0.11), (0.9, 0.95, 0.95), (0.1, 0.24, 0.2), 2)
    facade(folder, "Plaster", ("Plaster/Beige Wall 001", 4.0, {"tint": (1.22, 1.24, 1.28)}),
           ("Wood/Brown Planks 03", 1.0, {"tint": (1.15, 0.86, 0.66), "turn": True}), concrete,
           (0.12, 0.125, 0.13), (0.3, 0.31, 0.32), (1.4, 1.2, 1.0), (0.09, 0.2, 0.36), 3)
    facade(folder, "Office", ("Concrete/Concrete Floor Worn 001", 4.0, {"tint": (1.5, 1.52, 1.62), "gain": 0.6}),
           ("Concrete/Concrete Floor Worn 001", 4.0, {"tint": (0.95, 1.05, 1.2), "rough": (0.1, 0.5), "gain": 0.4}), concrete,
           (0.62, 0.64, 0.66), (0.62, 0.63, 0.65), (0.6, 0.7, 0.8), (0.12, 0.13, 0.14), 4, 0.22)

    s = Sheet("inside")
    s.tile("wall", "Wood/Laminate Floor 02", 2.0)
    s.tile("trim", "Tiles/Interior Tiles", 2.0)
    s.tile("core", *concrete[:2], **concrete[2])
    for i, (cell, color, rough, metal) in enumerate((
            ("red", (0.5, 0.13, 0.1), 0.9, 0), ("blue", (0.14, 0.24, 0.42), 0.9, 0), ("green", (0.2, 0.32, 0.22), 0.9, 0),
            ("white", (0.82, 0.81, 0.78), 0.5, 0), ("black", (0.06, 0.06, 0.065), 0.4, 0), ("ceiling", (0.78, 0.77, 0.74), 0.9, 0),
            ("lamp", (1, 0.97, 0.9), 0.4, 0), ("card", (0.6, 0.45, 0.29), 0.9, 0), ("steel", (0.6, 0.61, 0.62), 0.35, 0.9),
            ("plant", (0.16, 0.32, 0.1), 0.7, 0), ("metal", (0.34, 0.2, 0.13), 0.75, 0.5), ("carpet", (0.27, 0.29, 0.33), 1, 0))):
        s.fill(cell, color, rough, metal, 0.07, i)
    s.tile("oak", "Wood/Oak Veneer 01", 1.0)
    s.tile("dark", "Wood/Dark Wood", 1.0)
    s.paint("screen", lambda im, pen, w: (pen.rectangle((0, 0, w, w), (14, 18, 26)), [
        pen.line((w // 10, k * w // 12, w // 10 + (k * 37 % 60 + 20) * w // 100, k * w // 12), (90, 150, 210), max(w // 60, 1)) for k in range(2, 11)]), 0.15)

    def books(im, pen, w):
        rng = np.random.default_rng(4)
        for row in range(4):
            at = 0
            while at < w:
                wide, tall = int(rng.integers(w // 40, w // 16)), int(rng.integers(w // 7, w // 5))
                pen.rectangle((at, (row + 1) * w // 4 - tall, at + wide, (row + 1) * w // 4 - 3), tuple(int(v) for v in rng.integers(30, 170, 3)))
                at += wide + 1
    s.fill("books", (0.16, 0.1, 0.06), 0.8)
    s.paint("books", books, 0.8)
    s.save(folder, "Inside")

    s = Sheet("street")
    s.tile("wall", "Ground/Asphalt 02", 4.0, (1.05, 1.06, 1.1), gain=0.8)
    s.tile("trim", "Concrete/Concrete Floor 02", 2.0, (1.12, 1.14, 1.3), gain=0.8)
    s.joints("trim", 1.0)
    s.tile("core", "Ground/Forest Ground 01", 2.0, (0.62, 0.78, 0.5), gain=0.8)
    s.fill("white", (0.82, 0.82, 0.8), 0.7, 0, 0.2)
    s.fill("yellow", (0.8, 0.58, 0.12), 0.7, 0, 0.2)
    s.tile("kerb", "Concrete/Concrete Wall 008", 2.0, (1.1, 1.12, 1.2))
    s.tile("metal", "Metal/Rusty Metal 02", 1.0, (0.4, 0.33, 0.3))
    s.fill("manhole", (0.2, 0.2, 0.2), 0.6, 0.7)
    s.paint("manhole", lambda im, pen, w: [pen.ellipse((k, k, w - k, w - k), outline=(28, 28, 29), width=max(w // 70, 1)) for k in range(w // 20, w // 2, w // 14)] and
            [pen.line((k, 0, k, w), (62, 61, 60), max(w // 120, 1)) for k in range(0, w, w // 12)], 0.55, 0.7)
    s.fill("grate", (0.1, 0.1, 0.1), 0.6, 0.7)
    s.paint("grate", lambda im, pen, w: [pen.rectangle((k, w // 12, k + w // 22, w - w // 12), (8, 8, 8)) for k in range(w // 16, w - w // 16, w // 11)], 0.6, 0.6)
    s.tile("gravel", "Ground/Ganges River Pebbles", 1.0, (0.62, 0.58, 0.54))
    s.tile("soil", "Ground/Rock 01", 1.0, (0.62, 0.5, 0.4))
    s.fill("black", (0.05, 0.05, 0.05), 0.8)
    s.save(folder, "Street")

    s = Sheet("props", 2048)
    s.fill("wall", (0.92, 0.92, 0.92), 0.24, 0.15, 0.01)  # (car paint: the car's tint is its colour)
    s.tile("trim", "Metal/Corrugated Iron", 1.0)
    s.tile("core", "Metal/Rusty Metal 02", 1.0, (0.35, 0.3, 0.28))
    for i, (cell, color, rough, metal) in enumerate((
            ("rubber", (0.055, 0.055, 0.06), 0.9, 0), ("metal", (0.2, 0.21, 0.22), 0.4, 0.8), ("red", (0.62, 0.07, 0.05), 0.4, 0),
            ("green", (0.08, 0.25, 0.16), 0.45, 0), ("yellow", (0.85, 0.6, 0.06), 0.45, 0), ("black", (0.045, 0.045, 0.05), 0.45, 0),
            ("white", (0.85, 0.84, 0.8), 0.5, 0), ("fabric", (0.13, 0.13, 0.14), 0.95, 0), ("headlight", (0.95, 0.96, 1), 0.08, 0.3),
            ("taillight", (0.7, 0.03, 0.02), 0.12, 0.1))):
        s.fill(cell, color, rough, metal, 0.04, i)
    s.tile("wood", "Wood/Brown Planks 03", 1.0, (1.1, 0.8, 0.6))
    s.tile("concrete", "Concrete/Concrete Wall 008", 2.0)
    s.tile("bark", "Wood/Old Planks 02", 1.0, (0.75, 0.66, 0.56), turn=True)
    s.glass("glass0", 77, "clear")

    def rim(im, pen, w):
        pen.rectangle((0, 0, w, w), (16, 16, 17))
        pen.ellipse((w * 0.2, w * 0.2, w * 0.8, w * 0.8), (120, 122, 126))
        for k in range(5):
            a = k * np.pi * 2 / 5
            for d in (-0.32, 0.32):
                pen.line((w / 2 + np.cos(a + d) * w * 0.1, w / 2 + np.sin(a + d) * w * 0.1, w / 2 + np.cos(a + d * 0.6) * w * 0.27, w / 2 + np.sin(a + d * 0.6) * w * 0.27), (24, 24, 26), max(w // 16, 1))
        pen.ellipse((w * 0.2, w * 0.2, w * 0.8, w * 0.8), outline=(170, 172, 176), width=max(w // 40, 1))
        pen.ellipse((w * 0.45, w * 0.45, w * 0.55, w * 0.55), (70, 71, 74))
    s.paint("rim", rim, 0.4, 0.5)

    def plate(im, pen, w):
        pen.rectangle((0, 0, w, w), (232, 232, 226))
        pen.text((w / 2, w / 2), "FAL 204", (30, 40, 90), font=ImageFont.truetype("arialbd.ttf", w // 5), anchor="mm")
    s.paint("plate", plate, 0.5)
    s.save(folder, "Props")

    leaves(os.path.join(folder, "Leaves_color.png"))


def leaves(path, n=1024):
    rng = np.random.default_rng(9)
    big = Image.new("RGBA", (n * 2, n * 2), (52, 84, 26, 0))
    pen = ImageDraw.Draw(big)
    c = n
    for i in range(1500):
        a, r = rng.uniform(0, 2 * np.pi), n * 0.93 * np.sqrt(rng.random())
        r *= 0.82 + 0.18 * np.sin(a * 5 + 1)
        x, y = c + np.cos(a) * r, c + np.sin(a) * r
        long, turn = rng.uniform(26, 46) * n / 512, a + rng.normal(0, 0.8)
        d, e = np.array([np.cos(turn), np.sin(turn)]), np.array([-np.sin(turn), np.cos(turn)])
        k = rng.uniform(0.55, 1.15) * (0.75 + 0.35 * i / 1500)
        leaf = [tuple(np.array([x, y]) + d * long * t + e * long * s) for t, s in ((0, 0), (0.25, 0.2), (0.55, 0.24), (0.85, 0.1), (1, 0), (0.85, -0.1), (0.55, -0.24), (0.25, -0.2))]
        pen.polygon(leaf, (int(74 * k), int(112 * k), int(36 * k), 255))
        pen.line((leaf[0], leaf[4]), (int(100 * k), int(138 * k), int(56 * k), 255), max(n // 340, 1))
    big.resize((n, n), Image.LANCZOS).save(path)


if __name__ == "__main__":
    import sys
    make(sys.argv[1])
