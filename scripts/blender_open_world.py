# Builds an open world around a .blend's scatter assets (Blender, background):
#   blender -b -Y Proximity_Node_Example.blend --python scripts/blender_open_world.py -- out.blend
#
# The source scene stays at the centre (the spawn area). Around it:
# - "World Terrain": 2 x 2 km of hills in a valley ringed by mountains, the source's ground
#   material (tinted greener) at the same texel density (its UVs line up with the source
#   plane), cliff rock on steep faces. The terrain's edge meets the source plane's edge.
# - The leaf atlases' colour is bled under their transparent texels (no white fringes).
# - Trees built here from the plant atlas sprites (oak, birch, fir, plus fallen logs) and two
#   generated bark textures (packed).
# - "World Scatter" Geometry Nodes on the terrain: trees, firs, saplings, bushes, grass,
#   flowers, rocks, boulders and logs. Where each grows comes from vertex groups on the
#   terrain (weight-paintable); how much from the modifier's inputs.
#   Grass, flowers and bushes cover all walkable ground at full density within "Detail
#   Range" of the active camera, thinning beyond it (0 = full density everywhere).
#   "Viewport Display" thins every layer in the viewport only (renders get everything).
# - Ground and cliff shaders are texture-bombed (each Voronoi cell rotates and offsets the
#   textures; a second cell layer hides the seams) with slow colour variation on top, so
#   nothing visibly repeats. (Shader-only: a glTF export gets the plain textures.)
#
# With --forest after the output path: a dense forest instead. 800 x 800 m of gently rolling
# ground (no mountains, no cliffs), broadleaf trees everywhere with fir stands and a few glades,
# bushes, saplings and logs under them, grass on all of it; the source scene in a clearing.

import math
import random
import sys

import bmesh
import bpy
import numpy as np
from mathutils import Matrix, Vector, bvhtree, noise

args = sys.argv[sys.argv.index("--") + 1:]
out = args[0]
FOREST = "--forest" in args[1:]

HALF = 400.0 if FOREST else 1000.0   # world half-size (m)
CELLS = 400 if FOREST else 1000      # terrain grid cells per side (2 m)
SPAWN = 16.0           # half-size of the source plane
UV_TILE = 32.0         # metres per UV unit (the source plane: 32 m = 0..1)

scene = bpy.context.scene
rng = random.Random(7)


def smoothstep(e0, e1, x):
    t = np.clip((x - e0) / (e1 - e0), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


def normalized(a):
    lo, hi = np.percentile(a, 1), np.percentile(a, 99)
    return np.clip((a - lo) / (hi - lo), 0.0, 1.0)


def collection(name, parent):
    c = bpy.data.collections.new(name)
    parent.children.link(c)
    return c


# ---- terrain heights

n = CELLS + 1
xs = np.linspace(-HALF, HALF, n)
gx, gy = np.meshgrid(xs, xs)  # row = y
px, py = gx.ravel(), gy.ravel()
count = px.size
print(f"terrain: {count} vertices")


def field(fn, scale, offset):
    out_ = np.empty(count)
    for i in range(count):
        out_[i] = fn(Vector((px[i] / scale + offset[0], py[i] / scale + offset[1], offset[2])))
    return out_


hills = field(lambda p: noise.fractal(p, 1.0, 2.0, 6), 380.0, (3.1, 7.7, 0.5))
big = field(lambda p: noise.fractal(p, 1.0, 2.0, 3), 900.0, (11.3, 2.9, 1.5))
ridge = field(lambda p: noise.ridged_multi_fractal(p, 0.9, 2.1, 6, 1.0, 2.0), 650.0, (5.5, 1.3, 2.5))
warp = field(lambda p: noise.fractal(p, 1.0, 2.0, 3), 500.0, (8.8, 4.4, 3.5))

# Distance outside the source plane's square, and how far toward the world's edge.
dsq = np.hypot(np.maximum(np.abs(px) - SPAWN, 0), np.maximum(np.abs(py) - SPAWN, 0))
edge = np.maximum(np.abs(px), np.abs(py)) / HALF + 0.12 * (normalized(warp) - 0.5) * 2
mountains = 330.0 * normalized(ridge) ** 1.6 * smoothstep(0.55, 0.97, edge)
valley = 34.0 * (normalized(hills) - 0.5) * 2 + 95.0 * normalized(big) ** 2.2
flat = smoothstep(8.0, 260.0, dsq)
height = valley * flat + mountains * smoothstep(0.0, 400.0, dsq)
if FOREST:  # rolling forest floor: a few metres of hills on a slow rise, nothing steep
    height = (5.0 * (normalized(hills) - 0.5) * 2 + 16.0 * normalized(big) ** 1.5) * flat

# Meet the source plane: under it the terrain follows its surface 4 cm down; outside, the
# hills grow from its edge.
plane = bpy.data.objects["Plane"]
pverts = [plane.matrix_world @ v.co for v in plane.data.vertices]
ptree = bvhtree.BVHTree.FromPolygons(pverts, [tuple(p.vertices) for p in plane.data.polygons])
pmin = Vector((min(v.x for v in pverts), min(v.y for v in pverts)))
pmax = Vector((max(v.x for v in pverts), max(v.y for v in pverts)))
near = np.nonzero(dsq < 24.0)[0]
for i in near:
    cx = min(max(px[i], pmin.x + 0.05), pmax.x - 0.05)
    cy = min(max(py[i], pmin.y + 0.05), pmax.y - 0.05)
    hit = ptree.ray_cast(Vector((cx, cy, 50.0)), Vector((0, 0, -1)))
    if hit[0] is None:
        continue
    inside = pmin.x <= px[i] <= pmax.x and pmin.y <= py[i] <= pmax.y
    surface = hit[0].z - (0.04 if inside else 0.0)
    t = float(smoothstep(0.0, 24.0, dsq[i]))
    height[i] = surface * (1 - t) + height[i] * t

pz = height

# ---- terrain mesh

mesh = bpy.data.meshes.new("World Terrain")
mesh.vertices.add(count)
mesh.vertices.foreach_set("co", np.column_stack([px, py, pz]).astype(np.float32).ravel())
cell = np.arange(CELLS)
ci, cj = np.meshgrid(cell, cell)  # cj = row (y), ci = column (x)
a = (cj * n + ci).ravel()
quads = np.column_stack([a, a + 1, a + 1 + n, a + n])
# Faces fully under the source plane are left out (it is the ground there).
qx = px[quads].mean(axis=1)
qy = py[quads].mean(axis=1)
keep = ~((np.abs(qx) < SPAWN - 2.0) & (np.abs(qy) < SPAWN - 2.0))
quads = quads[keep]
mesh.loops.add(quads.size)
mesh.loops.foreach_set("vertex_index", quads.ravel().astype(np.int32))
mesh.polygons.add(len(quads))
mesh.polygons.foreach_set("loop_start", (np.arange(len(quads)) * 4).astype(np.int32))
mesh.update()
mesh.validate()
mesh.polygons.foreach_set("use_smooth", np.ones(len(quads), dtype=bool))


# ---- generated textures (tileable: filtered noise)


def periodic_noise(size, fx, fy, seed):
    r = np.random.default_rng(seed)
    f = np.fft.fft2(r.standard_normal((size, size)))
    ky = np.fft.fftfreq(size)[:, None]
    kx = np.fft.fftfreq(size)[None, :]
    v = np.real(np.fft.ifft2(f * np.exp(-((kx / fx) ** 2 + (ky / fy) ** 2))))
    return (v - v.mean()) / v.std()


def image(name, rgb, colorspace):
    size = rgb.shape[0]
    img = bpy.data.images.new(name, size, size, alpha=False)
    img.colorspace_settings.name = colorspace
    px_ = np.ones((size, size, 4), dtype=np.float32)
    px_[..., :3] = rgb
    img.pixels.foreach_set(px_.ravel())
    img.pack()
    return img


def normal_map(h, strength):
    dx = (np.roll(h, -1, 1) - np.roll(h, 1, 1)) * 0.5 * strength
    dy = (np.roll(h, -1, 0) - np.roll(h, 1, 0)) * 0.5 * strength
    nrm = np.stack([-dx, -dy, np.ones_like(h)], -1)
    nrm /= np.linalg.norm(nrm, axis=-1, keepdims=True)
    return nrm * 0.5 + 0.5


S = 1024
ridges = periodic_noise(S, 0.035, 0.004, 1)
fine = periodic_noise(S, 0.2, 0.05, 2)
h_oak = np.clip(1.0 - np.abs(ridges) ** 0.6 * 0.9 + 0.15 * fine, 0, 1)
tone = normalized(periodic_noise(S, 0.01, 0.01, 3))[..., None]
oak_rgb = (np.array([0.05, 0.035, 0.025]) + h_oak[..., None] * np.array([0.30, 0.24, 0.18])) * (0.8 + 0.4 * tone)
lent = periodic_noise(S, 0.004, 0.06, 4)  # wide horizontal marks
spots = periodic_noise(S, 0.02, 0.02, 5)
dark = np.clip(smoothstep(1.3, 1.9, lent) + 0.7 * smoothstep(1.6, 2.4, spots), 0, 1)
h_birch = 1 - dark + 0.05 * fine
birch_rgb = np.array([0.78, 0.76, 0.71]) * (1 - dark[..., None] * 0.92) * (0.9 + 0.15 * tone)


def textured(name, rgb, h, strength, roughness):
    m = bpy.data.materials.new(name)
    if m.node_tree is None:
        m.use_nodes = True
    tree = m.node_tree
    bsdf = next(nd for nd in tree.nodes if nd.type == "BSDF_PRINCIPLED")
    bsdf.inputs["Roughness"].default_value = roughness
    col = tree.nodes.new("ShaderNodeTexImage")
    col.image = image(name + "_color", rgb, "sRGB")
    nrm = tree.nodes.new("ShaderNodeTexImage")
    nrm.image = image(name + "_normal", normal_map(h, strength), "Non-Color")
    nmap = tree.nodes.new("ShaderNodeNormalMap")
    col.location, nrm.location, nmap.location = (-600, 300), (-600, -100), (-300, -100)
    tree.links.new(col.outputs["Color"], bsdf.inputs["Base Color"])
    tree.links.new(nrm.outputs["Color"], nmap.inputs["Color"])
    tree.links.new(nmap.outputs["Normal"], bsdf.inputs["Normal"])
    return m


# ---- textures: leaf atlases without white fringes, a grassier ground


def pixels(img):
    a = np.empty(img.size[0] * img.size[1] * 4, dtype=np.float32)
    img.pixels.foreach_get(a)
    return a.reshape(img.size[1], img.size[0], 4)


def bleed(img):
    """Fills the colour under transparent texels from the nearest opaque ones (push-pull), so
    mipmaps and filtering at leaf edges don't pull in the atlas's white background."""
    p = pixels(img)
    a = (p[..., 3] > 0.5).astype(np.float32)
    levels = [(p[..., :3] * a[..., None], a)]
    while levels[-1][1].shape[0] > 1 and levels[-1][1].shape[1] > 1:
        c, w = levels[-1]
        h2, w2 = c.shape[0] // 2 * 2, c.shape[1] // 2 * 2
        c, w = c[:h2, :w2], w[:h2, :w2]
        levels.append(((c[0::2, 0::2] + c[1::2, 0::2] + c[0::2, 1::2] + c[1::2, 1::2]),
                       (w[0::2, 0::2] + w[1::2, 0::2] + w[0::2, 1::2] + w[1::2, 1::2])))
    filled = None
    for c, w in reversed(levels):
        mean = c / np.maximum(w, 1e-6)[..., None]
        if filled is not None:
            up = np.repeat(np.repeat(filled, 2, 0), 2, 1)
            up = np.pad(up, ((0, c.shape[0] - up.shape[0]), (0, c.shape[1] - up.shape[1]), (0, 0)), mode="edge")
            mean = np.where((w > 0)[..., None], mean, up[: c.shape[0], : c.shape[1]])
        filled = mean
    p[..., :3] = np.where((p[..., 3] > 0.5)[..., None], p[..., :3], filled)
    img.pixels.foreach_set(p.ravel())
    img.pack()


for img in bpy.data.images:
    if img.name.startswith("plants_") and "_atlas_color" in img.name:
        bleed(img)
        print(f"bled {img.name}")

ground_src = bpy.data.materials["ground material"]
ground = ground_src.copy()
ground.name = "terrain ground"
for node in ground.node_tree.nodes:
    if node.type == "TEX_IMAGE" and node.image and node.image.name.startswith("Ground037_2K_Color"):
        src = node.image
        tinted = bpy.data.images.new("terrain_ground_color", src.size[0], src.size[1], alpha=False)
        p = pixels(src)
        mean = p[..., :3].reshape(-1, 3).mean(axis=0)
        # Toward a dry, grassy olive, keeping the texture's own variation.
        p[..., :3] = np.clip(p[..., :3] * (np.array([0.34, 0.37, 0.17]) / mean), 0, 1)
        tinted.pixels.foreach_set(p.ravel())
        tinted.pack()
        node.image = tinted
    if node.type == "DISPLACEMENT":
        node.inputs["Scale"].default_value = 0.03
# The source's roughness map (0.46 on average) mirrors the sky; open ground went white.
bsdf = next(nd for nd in ground.node_tree.nodes if nd.type == "BSDF_PRINCIPLED")
bsdf.inputs["Specular IOR Level"].default_value = 0.3
rough = ground.node_tree.nodes.new("ShaderNodeMapRange")
rough.inputs["To Min"].default_value, rough.inputs["To Max"].default_value = 0.8, 1.0
ground.node_tree.links.new(bsdf.inputs["Roughness"].links[0].from_socket, rough.inputs["Value"])
ground.node_tree.links.new(rough.outputs["Result"], bsdf.inputs["Roughness"])

# Cliff rock on steep faces and high crags: layered rock, CLIFF_TILE metres per repeat.
CLIFF_TILE = 9.0
strata = periodic_noise(S, 0.004, 0.03, 6)
blocks = periodic_noise(S, 0.03, 0.03, 7)
grain = periodic_noise(S, 0.25, 0.25, 8)
cracks = 1.0 - smoothstep(0.0, 0.18, np.abs(blocks))
h_cliff = np.clip(0.5 * normalized(strata) + 0.3 * normalized(blocks) + 0.2 * normalized(grain) - 0.35 * cracks, 0, 1)
cliff_rgb = np.array([0.33, 0.30, 0.27]) * (0.55 + 0.7 * h_cliff[..., None]) * (0.85 + 0.3 * tone)
cliff = textured("cliff rock", cliff_rgb, h_cliff, 5.0, 0.85)


def enabled(sockets, name):
    return next(s for s in sockets if s.name == name and s.enabled)


def untile(mat, cells, macro_scale):
    """Texture bombing: every Voronoi cell (1/cells UV units) samples the textures with its own
    rotation and offset; a second cell layer, shifted half a cell, takes over near the first
    one's edges, so no seam shows. Normal maps are rotated back into the surface's frame.
    On top, slow noise varies brightness and dryness (macro_scale: noise scale in metres^-1)."""
    nt = mat.node_tree
    N, L = nt.nodes, nt.links
    imgs = [nd for nd in N if nd.type == "TEX_IMAGE"]
    linked = [nd for nd in imgs if nd.inputs["Vector"].is_linked]
    if linked:
        src = linked[0].inputs["Vector"].links[0].from_socket
    else:
        src = N.new("ShaderNodeUVMap").outputs["UV"]

    def node(kind, loc, **props):
        nd = N.new(kind)
        nd.location = loc
        for k, v in props.items():
            setattr(nd, k, v)
        return nd

    layers = []
    for k in range(2):
        y = -900 - 500 * k
        shift = node("ShaderNodeVectorMath", (-1800, y), operation="ADD")
        shift.inputs[1].default_value = (0.5 / cells * k, 0.37 / cells * k, 0.0)
        L.new(src, shift.inputs[0])
        cell = node("ShaderNodeTexVoronoi", (-1600, y), voronoi_dimensions="2D", feature="F1")
        edge = node("ShaderNodeTexVoronoi", (-1600, y - 250), voronoi_dimensions="2D", feature="DISTANCE_TO_EDGE")
        for v in (cell, edge):
            v.inputs["Scale"].default_value = cells
            L.new(shift.outputs[0], v.inputs["Vector"])
        sep = node("ShaderNodeSeparateXYZ", (-1400, y))
        L.new(cell.outputs["Color"], sep.inputs[0])
        angle = node("ShaderNodeMath", (-1250, y), operation="MULTIPLY")
        angle.inputs[1].default_value = math.tau
        L.new(sep.outputs["X"], angle.inputs[0])
        rot = node("ShaderNodeVectorRotate", (-1100, y), rotation_type="Z_AXIS")
        L.new(src, rot.inputs["Vector"])
        L.new(angle.outputs[0], rot.inputs["Angle"])
        offset = node("ShaderNodeVectorMath", (-1100, y - 200), operation="MULTIPLY")
        offset.inputs[1].default_value = (17.0, 17.0, 0.0)
        L.new(cell.outputs["Color"], offset.inputs[0])
        uv_k = node("ShaderNodeVectorMath", (-950, y), operation="ADD")
        L.new(rot.outputs[0], uv_k.inputs[0])
        L.new(offset.outputs[0], uv_k.inputs[1])
        layers.append((uv_k.outputs[0], angle.outputs[0], edge.outputs["Distance"]))
    weight = node("ShaderNodeMapRange", (-800, -900), interpolation_type="SMOOTHSTEP")
    weight.inputs["From Min"].default_value, weight.inputs["From Max"].default_value = 0.02, 0.12
    L.new(layers[0][2], weight.inputs["Value"])

    def to_surface(color, angle, loc):
        """Tangent-space normal colour sampled with UVs rotated by angle -> unrotated."""
        unpack = node("ShaderNodeVectorMath", loc, operation="MULTIPLY_ADD")
        unpack.inputs[1].default_value, unpack.inputs[2].default_value = (2, 2, 2), (-1, -1, -1)
        L.new(color, unpack.inputs[0])
        back = node("ShaderNodeVectorRotate", (loc[0] + 150, loc[1]), rotation_type="Z_AXIS", invert=True)
        L.new(unpack.outputs[0], back.inputs["Vector"])
        L.new(angle, back.inputs["Angle"])
        pack = node("ShaderNodeVectorMath", (loc[0] + 300, loc[1]), operation="MULTIPLY_ADD")
        pack.inputs[1].default_value, pack.inputs[2].default_value = (0.5, 0.5, 0.5), (0.5, 0.5, 0.5)
        L.new(back.outputs[0], pack.inputs[0])
        return pack.outputs[0]

    base_color = None
    for img in imgs:
        users = [(l.to_socket) for l in img.outputs["Color"].links]
        if not users:
            continue
        twin = node("ShaderNodeTexImage", (img.location.x, img.location.y - 300), image=img.image,
                    interpolation=img.interpolation, extension=img.extension)
        L.new(layers[0][0], img.inputs["Vector"])
        L.new(layers[1][0], twin.inputs["Vector"])
        a, b = img.outputs["Color"], twin.outputs["Color"]
        if any(s.node.type == "NORMAL_MAP" for s in users):
            a = to_surface(a, layers[0][1], (img.location.x + 300, img.location.y))
            b = to_surface(b, layers[1][1], (img.location.x + 300, img.location.y - 300))
        mix = node("ShaderNodeMix", (img.location.x + 750, img.location.y), data_type="RGBA")
        L.new(weight.outputs[0], enabled(mix.inputs, "Factor"))
        L.new(b, enabled(mix.inputs, "A"))
        L.new(a, enabled(mix.inputs, "B"))
        for s in users:
            L.new(enabled(mix.outputs, "Result"), s)
            if s.node.type == "BSDF_PRINCIPLED" and s.name == "Base Color":
                base_color = s

    if base_color is not None and base_color.is_linked:
        coords = node("ShaderNodeTexCoord", (-800, 600))
        color = base_color.links[0].from_socket
        for i, (scale, lo, hi, tint) in enumerate(((macro_scale, 0.72, 1.18, (1, 1, 1)),
                                                   (macro_scale * 0.3, 0.0, 0.55, (1.08, 0.9, 0.62)))):
            nz = node("ShaderNodeTexNoise", (-600, 600 - 300 * i))
            nz.inputs["Scale"].default_value = scale
            nz.inputs["Detail"].default_value = 4.0
            L.new(coords.outputs["Object"], nz.inputs["Vector"])
            ramp = node("ShaderNodeMapRange", (-400, 600 - 300 * i))
            ramp.inputs["From Min"].default_value, ramp.inputs["From Max"].default_value = 0.35, 0.65
            ramp.inputs["To Min"].default_value, ramp.inputs["To Max"].default_value = lo, hi
            L.new(nz.outputs["Fac"], ramp.inputs["Value"])
            mix = node("ShaderNodeMix", (-200 + 200 * i, 450), data_type="RGBA", blend_type="MULTIPLY")
            L.new(color, enabled(mix.inputs, "A"))
            if i == 0:  # brightness
                enabled(mix.inputs, "Factor").default_value = 1.0
                L.new(ramp.outputs[0], enabled(mix.inputs, "B"))
            else:       # dry patches
                L.new(ramp.outputs[0], enabled(mix.inputs, "Factor"))
                enabled(mix.inputs, "B").default_value = (*tint, 1.0)
            color = enabled(mix.outputs, "Result")
        L.new(color, base_color)


untile(ground, 0.45, 0.02)
untile(cliff, 0.5, 0.01)
# The source plane takes the same ground, so the spawn area doesn't end at a visible edge.
plane.data.materials[0] = ground
mesh.materials.append(ground)
mesh.materials.append(cliff)
fn = np.empty(len(quads) * 3, dtype=np.float32)
mesh.polygons.foreach_get("normal", fn)
fn = fn.reshape(-1, 3)
fh = pz[quads].mean(axis=1)
is_cliff = (fn[:, 2] < 0.74) | ((fh > 210) & (fn[:, 2] < 0.9))
mesh.polygons.foreach_set("material_index", is_cliff.astype(np.int32))

# Ground UVs line up with the source plane's; cliffs are projected from the side they face,
# so steep faces aren't stretched.
uv = mesh.uv_layers.new(name="UVMap")
lv = quads.ravel()
lf = np.repeat(np.arange(len(quads)), 4)
side_x = np.abs(fn[lf, 0]) > np.abs(fn[lf, 1])
u = np.where(is_cliff[lf], np.where(side_x, py[lv], px[lv]) / CLIFF_TILE, (px[lv] + SPAWN) / UV_TILE)
v = np.where(is_cliff[lf], pz[lv] / CLIFF_TILE, (py[lv] + SPAWN) / UV_TILE)
uv.data.foreach_set("uv", np.column_stack([u, v]).astype(np.float32).ravel())

terrain = bpy.data.objects.new("World Terrain", mesh)
world_coll = collection("World", scene.collection)
world_coll.objects.link(terrain)

# ---- scatter masks (vertex groups, so they can be weight-painted)

vn = np.empty(count * 3, dtype=np.float32)
mesh.vertices.foreach_get("normal", vn)
slope = 1.0 - vn.reshape(-1, 3)[:, 2]
forest_n = field(lambda p: noise.fractal(p, 1.0, 2.0, 5), 340.0, (21.0, 3.0, 4.5))
patch_n = field(lambda p: noise.fractal(p, 1.0, 2.0, 3), 55.0, (2.0, 17.0, 5.5))
rock_n = field(lambda p: noise.fractal(p, 1.0, 2.0, 3), 120.0, (9.0, 9.0, 6.5))
fz = normalized(forest_n)
clear = smoothstep(SPAWN + 6.0, SPAWN + 26.0, dsq)  # the source scene keeps its own scatter
clear_small = smoothstep(0.0, 2.0, dsq)  # grass and flowers grow up to its edge
flatish = 1.0 - smoothstep(0.22, 0.42, slope)
forest = smoothstep(0.48, 0.62, fz)
masks = {
    "trees": forest * flatish * (1 - smoothstep(70, 150, pz)) * clear,
    "firs": smoothstep(0.36, 0.52, fz) * smoothstep(40, 120, pz) * (1 - smoothstep(0.3, 0.5, slope))
    * (1 - smoothstep(230, 290, pz)) * clear,
    "meadow": (1 - forest) * flatish * (1 - smoothstep(150, 230, pz)) * clear,
    "flowers": (1 - 0.8 * forest) * flatish * (0.15 + 0.85 * smoothstep(0.5, 0.72, normalized(patch_n)))
    * (1 - smoothstep(150, 220, pz)) * clear_small,
    "rocks": np.clip(0.2 + smoothstep(0.15, 0.45, slope) + 0.6 * smoothstep(150, 260, pz), 0, 1) * clear,
    "boulders": np.clip(0.8 * smoothstep(0.2, 0.5, slope) + 0.6 * smoothstep(0.65, 0.85, normalized(rock_n)), 0, 1) * clear,
}
if FOREST:
    glade = 1 - smoothstep(0.24, 0.34, fz)  # a few open glades where the forest noise is low
    masks.update({
        "trees": (0.6 + 0.4 * smoothstep(0.35, 0.6, fz)) * (1 - glade) * flatish * clear,
        "firs": smoothstep(0.5, 0.68, fz) * (1 - glade) * clear,
        "meadow": glade * clear,
        "flowers": (0.08 + 0.92 * glade) * (0.2 + 0.8 * smoothstep(0.5, 0.72, normalized(patch_n))) * clear_small,
        "rocks": 0.3 * clear,
        "boulders": 0.5 * smoothstep(0.65, 0.85, normalized(rock_n)) * clear,
    })
masks["understory"] = np.clip(masks["trees"] + 0.8 * masks["firs"], 0, 1)
masks["bushes"] = np.clip(masks["understory"] + 0.3 * masks["meadow"], 0, 1)
# Grass on everything walkable: all but cliffs and the high peaks, a little thinner under trees.
masks["grass"] = ((1 - smoothstep(0.38, 0.58, slope)) * (1 - 0.85 * smoothstep(210, 290, pz))
                  * (1 - 0.25 * masks["understory"]) * clear_small)
for name, w in masks.items():
    vg = terrain.vertex_groups.new(name=name)
    q = np.round(w * 32).astype(int)
    for level in range(1, 33):
        idx = np.nonzero(q == level)[0]
        if idx.size:
            vg.add(idx.tolist(), level / 32.0, "REPLACE")
    print(f"mask {name}: mean {w.mean():.3f}")

oak_bark = textured("oak bark", oak_rgb, h_oak, 6.0, 0.9)
birch_bark = textured("birch bark", birch_rgb, h_birch, 2.0, 0.75)
leaves = bpy.data.materials["plants atlas 4 mat"]

# Sprites in plants_4_atlas (u0, u1, v0, v1), stem at v0.
OAK_LEAF = [(0.602, 0.742, 0.809, 0.992), (0.605, 0.754, 0.500, 0.777)]
ROSE_LEAF = (0.324, 0.617, 0.629, 0.996)
LILAC_LEAF = [(0.039, 0.160, 0.348, 0.516), (0.176, 0.305, 0.336, 0.520),
              (0.047, 0.164, 0.098, 0.266), (0.191, 0.309, 0.105, 0.266)]
FROND = (0.012, 0.210, 0.562, 0.988)

# ---- tree builder


class TreeMesh:
    def __init__(self):
        self.bm = bmesh.new()
        self.uv = self.bm.loops.layers.uv.new("UVMap")
        self.leaf_normals = {}  # vert -> normal

    def face(self, verts, uvs, mat):
        f = self.bm.faces.new(verts)
        f.material_index = mat
        for loop, t in zip(f.loops, uvs):
            loop[self.uv].uv = t
        return f

    def tube(self, pts, radii, sides, tile, cap=False):
        """A bark tube along pts; tile = metres per texture repeat."""
        frames = []
        t0 = (pts[1] - pts[0]).normalized()
        nrm = t0.orthogonal().normalized()
        for i in range(len(pts)):
            t = (pts[min(i + 1, len(pts) - 1)] - pts[max(i - 1, 0)]).normalized()
            nrm = (nrm - t * nrm.dot(t)).normalized()  # parallel transport
            frames.append((t, nrm, t.cross(nrm)))
        rings = []
        for p, r, (t, nv, bv) in zip(pts, radii, frames):
            rings.append([self.bm.verts.new(p + r * (math.cos(a) * nv + math.sin(a) * bv))
                          for a in (2 * math.pi * j / sides for j in range(sides))])
        urep = max(1, round(2 * math.pi * radii[0] / tile))
        v = 0.0
        for i in range(len(pts) - 1):
            v1 = v + (pts[i + 1] - pts[i]).length / tile
            for j in range(sides):
                k = (j + 1) % sides
                u0, u1 = urep * j / sides, urep * (j + 1) / sides
                self.face([rings[i][j], rings[i][k], rings[i + 1][k], rings[i + 1][j]],
                          [(u0, v), (u1, v), (u1, v1), (u0, v1)], 0)
            v = v1
        if cap:
            for ring, rev in ((rings[0], True), (rings[-1], False)):
                vs = list(reversed(ring)) if rev else ring
                c = sum((x.co for x in vs), Vector()) / len(vs)
                self.face(vs, [(0.5 + 0.1 * (x.co - c).normalized().dot(frames[0][1]),
                                0.5 + 0.1 * (x.co - c).normalized().dot(frames[0][2])) for x in vs], 0)

    def card(self, pivot, direction, right, width, length, rect, normal_fn):
        u0, u1, v0, v1 = rect
        hw = right * (width * 0.5)
        tip = direction * length
        vs = [self.bm.verts.new(c) for c in (pivot - hw, pivot + hw, pivot + hw + tip, pivot - hw + tip)]
        self.face(vs, [(u0, v0), (u1, v0), (u1, v1), (u0, v1)], 1)
        for x in vs:
            self.leaf_normals[x] = normal_fn(x.co)

    def finish(self, name, bark_mat):
        me = bpy.data.meshes.new(name)
        self.bm.verts.index_update()
        for f in self.bm.faces:
            f.smooth = True
        self.bm.to_mesh(me)
        me.materials.append(bark_mat)
        me.materials.append(leaves)
        # Leaf cards shade with normals pointing out of the crown (soft, rounded canopies);
        # bark keeps its smooth normals.
        corner = [Vector(c.vector) for c in me.corner_normals]
        lookup = {v.index: nrm for v, nrm in self.leaf_normals.items()}
        normals = [lookup.get(me.loops[i].vertex_index, corner[i]) for i in range(len(me.loops))]
        me.normals_split_custom_set(normals)
        self.bm.free()
        return me


def rand_unit(r):
    while True:
        v = Vector((r.uniform(-1, 1), r.uniform(-1, 1), r.uniform(-1, 1)))
        if 0.01 < v.length_squared <= 1:
            return v.normalized()


def branch_path(r, start, direction, length, gravity, wobble, step):
    pts = [start.copy()]
    d = direction.normalized()
    segs = max(3, int(length / step))
    for _ in range(segs):
        d = (d + rand_unit(r) * wobble + Vector((0, 0, -gravity))).normalized()
        pts.append(pts[-1] + d * (length / segs))
    return pts


def broadleaf(name, seed, height, radius, kind):
    r = random.Random(seed)
    tm = TreeMesh()
    birch = kind == "birch"
    bark_mat = birch_bark if birch else oak_bark
    tile = 0.8 if birch else 1.2
    trunk_len = height * (0.85 if birch else 0.62)
    trunk = branch_path(r, Vector((0, 0, -0.6)), Vector((r.uniform(-0.05, 0.05), r.uniform(-0.05, 0.05), 1)),
                        trunk_len + 0.6, 0.0, 0.04, 0.8)
    def trunk_r(t):
        flare = 1.0 + 0.6 * max(0.0, 1.0 - t * 12.0) ** 2
        return radius * (1.0 - 0.75 * t) * flare
    tm.tube(trunk, [trunk_r(i / (len(trunk) - 1)) for i in range(len(trunk))], 12, tile)
    crown = Vector((0, 0, trunk_len * (0.9 if birch else 1.0)))
    leaf_spots = []  # (point, branch direction)
    n_main = r.randint(7, 10) if not birch else r.randint(9, 13)
    for b in range(n_main):
        t = r.uniform(0.45 if not birch else 0.35, 0.95)
        i = t * (len(trunk) - 1)
        base = trunk[int(i)].lerp(trunk[min(int(i) + 1, len(trunk) - 1)], i - int(i))
        az = 2 * math.pi * (b / n_main + r.uniform(-0.1, 0.1))
        up = r.uniform(0.35, 0.9) if not birch else r.uniform(0.6, 1.2)
        d = Vector((math.cos(az), math.sin(az), up))
        length = height * (0.42 if not birch else 0.28) * (1.15 - 0.5 * t) * r.uniform(0.8, 1.15)
        rad = trunk_r(t) * (0.55 if not birch else 0.35)
        path = branch_path(r, base, d, length, 0.03 if not birch else 0.05, 0.12, 0.6)
        tm.tube(path, [rad * (1 - 0.8 * k / (len(path) - 1)) + 0.01 for k in range(len(path))], 7, tile)
        for k in range(len(path) // 2, len(path)):
            leaf_spots.append((path[k], d))
        for s in range(r.randint(3, 5)):
            st = r.uniform(0.3, 0.9)
            j = st * (len(path) - 1)
            sb = path[int(j)].lerp(path[min(int(j) + 1, len(path) - 1)], j - int(j))
            sd = (d.normalized() + rand_unit(r) * 0.9 + Vector((0, 0, 0.35))).normalized()
            sl = length * r.uniform(0.3, 0.5)
            sp = branch_path(r, sb, sd, sl, 0.04, 0.2, 0.5)
            sr = rad * (1 - 0.8 * st) * 0.6
            tm.tube(sp, [sr * (1 - 0.7 * k / (len(sp) - 1)) + 0.006 for k in range(len(sp))], 5, tile)
            for k in range(1, len(sp)):
                leaf_spots.append((sp[k], sd))
    def leaf_normal(co):
        return ((co - crown).normalized() + Vector((0, 0, 0.45))).normalized()
    n_leaves = 2600 if not birch else 2200
    for _ in range(n_leaves):
        p, bd = leaf_spots[r.randrange(len(leaf_spots))]
        pivot = p + rand_unit(r) * r.uniform(0.0, 0.45)
        out_dir = (pivot - crown).normalized()
        if birch:  # birch leaves hang
            ld = (out_dir * 0.4 + rand_unit(r) * 0.6 + Vector((0, 0, -0.7))).normalized()
            rect = r.choice(LILAC_LEAF)
            w, l = 0.16, 0.22
        elif r.random() < 0.55:
            ld = (out_dir * 0.6 + rand_unit(r) * 0.7 + Vector((0, 0, 0.2))).normalized()
            rect = ROSE_LEAF
            w, l = 0.55, 0.68
        else:
            ld = (out_dir * 0.6 + rand_unit(r) * 0.7 + Vector((0, 0, 0.2))).normalized()
            rect = r.choice(OAK_LEAF)
            w, l = 0.26, 0.4
        s = r.uniform(0.8, 1.25)
        right = ld.cross(rand_unit(r)).normalized()
        tm.card(pivot, ld, right, w * s, l * s, rect, leaf_normal)
    return tm.finish(name, bark_mat)


def fir(name, seed, height, radius):
    r = random.Random(seed)
    tm = TreeMesh()
    trunk = branch_path(r, Vector((0, 0, -0.6)), Vector((0, 0, 1)), height + 0.6, 0.0, 0.015, 1.0)
    tm.tube(trunk, [radius * (1 - 0.92 * i / (len(trunk) - 1)) * (1 + 0.5 * max(0, 1 - i * 3 / len(trunk)) ** 2)
                    for i in range(len(trunk))], 10, 1.2)
    def fir_normal(co):
        return (Vector((co.x, co.y, 0)).normalized() * 0.8 + Vector((0, 0, 0.6))).normalized()
    h0 = r.uniform(1.4, 2.8)
    reach = height * r.uniform(0.2, 0.26)
    z = h0
    while z < height - 0.3:
        t = (z - h0) / (height - h0)
        length = reach * (1 - t) ** 0.85 + 0.35
        n_boughs = max(4, int(5 + 5 * (1 - t)))
        az0 = r.uniform(0, 2 * math.pi)
        for b in range(n_boughs):
            az = az0 + 2 * math.pi * b / n_boughs + r.uniform(-0.2, 0.2)
            out_ = Vector((math.cos(az), math.sin(az), 0))
            droop = r.uniform(-0.55, -0.15) + 0.4 * t
            d = (out_ + Vector((0, 0, droop))).normalized()
            pivot = Vector((0, 0, z)) - out_ * 0.05
            side = out_.cross(Vector((0, 0, 1))).normalized()
            l = length * r.uniform(0.85, 1.1)
            w = l * 0.5
            # A flat frond plus one tilted either way, for volume from every angle.
            tm.card(pivot, d, side, w, l, FROND, fir_normal)
            tilt = Matrix.Rotation(r.choice((-1, 1)) * r.uniform(0.6, 0.9), 3, d)
            tm.card(pivot + d * 0.1, d, tilt @ side, w * 0.85, l * 0.9, FROND, fir_normal)
        z += r.uniform(0.35, 0.6) * (1.0 - 0.4 * t)
    for k in range(4):  # top tuft
        d = (Vector((0, 0, 1)) + rand_unit(r) * 0.25).normalized()
        tm.card(Vector((0, 0, height - 0.6)), d, d.orthogonal().normalized(), 0.35, 0.9, FROND, fir_normal)
    return tm.finish(name, oak_bark)


def log(name, seed):
    r = random.Random(seed)
    tm = TreeMesh()
    length, radius = r.uniform(4, 8), r.uniform(0.22, 0.4)
    pts = branch_path(r, Vector((-length / 2, 0, radius)), Vector((1, 0, 0)), length, 0.0, 0.03, 0.6)
    pts = [Vector((p.x, p.y, radius * 0.9)) for p in pts]
    tm.tube(pts, [radius * (1 - 0.25 * k / (len(pts) - 1)) for k in range(len(pts))], 10, 1.2, cap=True)
    return tm.finish(name, oak_bark)


assets = collection("World Assets", scene.collection)
groups = {}
specs = {
    "world trees": [("oak A", lambda: broadleaf("oak A", 11, 13.0, 0.42, "oak")),
                    ("oak B", lambda: broadleaf("oak B", 12, 15.5, 0.5, "oak")),
                    ("oak C", lambda: broadleaf("oak C", 13, 11.0, 0.34, "oak")),
                    ("birch A", lambda: broadleaf("birch A", 21, 15.0, 0.2, "birch")),
                    ("birch B", lambda: broadleaf("birch B", 22, 12.5, 0.17, "birch"))],
    "world firs": [("fir A", lambda: fir("fir A", 31, 16.0, 0.34)),
                   ("fir B", lambda: fir("fir B", 32, 20.0, 0.42)),
                   ("fir C", lambda: fir("fir C", 33, 12.0, 0.26))],
    "world logs": [("log A", lambda: log("log A", 41)), ("log B", lambda: log("log B", 42)),
                   ("log C", lambda: log("log C", 43))],
}
for gi, (cname, items) in enumerate(specs.items()):
    c = collection(cname, assets)
    groups[cname] = c
    for k, (oname, build) in enumerate(items):
        me = build()
        ob = bpy.data.objects.new(oname, me)
        ob.location = (40 + 25 * k, 60 + 30 * gi, 0)  # (Reset Children puts instances at the origin)
        c.objects.link(ob)
        print(f"asset {oname}: {len(me.vertices)} vertices, {len(me.polygons)} faces")


def layer_collection(lc, name):
    if lc.collection.name == name:
        return lc
    for ch in lc.children:
        found = layer_collection(ch, name)
        if found:
            return found
    return None


layer_collection(bpy.context.view_layer.layer_collection, "World Assets").exclude = True

# ---- scatter (Geometry Nodes)

ng = bpy.data.node_groups.new("World Scatter", "GeometryNodeTree")
iface = ng.interface
iface.new_socket("Geometry", in_out="INPUT", socket_type="NodeSocketGeometry")
iface.new_socket("Geometry", in_out="OUTPUT", socket_type="NodeSocketGeometry")


def sock(name, kind, default, lo=None, hi=None, parent=None, subtype=None):
    s = iface.new_socket(name, in_out="INPUT", socket_type=kind, parent=parent)
    s.default_value = default
    if lo is not None:
        s.min_value = lo
    if hi is not None:
        s.max_value = hi
    return s


# (The glTF export evaluates the viewport's density: the forest's is higher so its export is dense.)
sock("Viewport Display", "NodeSocketFloat", 0.5 if FOREST else 0.12, 0.0, 1.0)
sock("Density Multiplier", "NodeSocketFloat", 1.0, 0.0, 10.0)
sock("Detail Range", "NodeSocketFloat", 220.0, 0.0, 100000.0)
sock("Far Density", "NodeSocketFloat", 0.04, 0.0, 1.0)

nodes, links = ng.nodes, ng.links
gin = nodes.new("NodeGroupInput")
gin.location = (-1600, 0)
gout = nodes.new("NodeGroupOutput")
gout.location = (1400, 0)
join = nodes.new("GeometryNodeJoinGeometry")
join.location = (1200, 0)
links.new(join.outputs[0], gout.inputs[0])
links.new(gin.outputs["Geometry"], join.inputs[0])


def math_node(op, a, b, loc):
    m = nodes.new("ShaderNodeMath")
    m.operation = op
    m.location = loc
    for slot, val in ((0, a), (1, b)):
        if isinstance(val, (int, float)):
            m.inputs[slot].default_value = val
        else:
            links.new(val, m.inputs[slot])
    return m.outputs[0]


# Viewport factor: 1 when rendering, "Viewport Display" in the viewport.
isvp = nodes.new("GeometryNodeIsViewport")
isvp.location = (-1600, 400)
thin = math_node("SUBTRACT", 1.0, gin.outputs["Viewport Display"], (-1400, 450))
thin = math_node("MULTIPLY", isvp.outputs[0], thin, (-1250, 450))
vpf = math_node("SUBTRACT", 1.0, thin, (-1100, 450))
gmul = gin.outputs["Density Multiplier"]

# Grass, flowers and bushes cover everything, at full density within "Detail Range" of the
# active camera, fading to "Far Density" at twice that (Detail Range 0: full everywhere).
cam = nodes.new("GeometryNodeInputActiveCamera")
cam.location = (-1600, 750)
cam_info = nodes.new("GeometryNodeObjectInfo")
cam_info.transform_space = "RELATIVE"
cam_info.location = (-1400, 750)
links.new(cam.outputs[0], cam_info.inputs["Object"])
pos = nodes.new("GeometryNodeInputPosition")
pos.location = (-1400, 900)
dist_cam = nodes.new("ShaderNodeVectorMath")
dist_cam.operation = "DISTANCE"
dist_cam.location = (-1200, 800)
links.new(pos.outputs[0], dist_cam.inputs[0])
links.new(cam_info.outputs["Location"], dist_cam.inputs[1])
fade = nodes.new("ShaderNodeMapRange")
fade.interpolation_type = "SMOOTHSTEP"
fade.location = (-1000, 800)
links.new(enabled(dist_cam.outputs, "Value"), fade.inputs["Value"])
links.new(gin.outputs["Detail Range"], fade.inputs["From Min"])
far_edge = math_node("MULTIPLY_ADD", gin.outputs["Detail Range"], 2.0, (-1200, 650))
far_edge.node.inputs[2].default_value = 0.001
links.new(far_edge, fade.inputs["From Max"])
fade.inputs["To Min"].default_value = 1.0
links.new(gin.outputs["Far Density"], fade.inputs["To Max"])
everywhere = math_node("LESS_THAN", gin.outputs["Detail Range"], 0.001, (-1000, 600))
near = math_node("MAXIMUM", fade.outputs["Result"], everywhere, (-800, 700))
NEAR_LAYERS = {"Grass", "Flowers", "Bushes"}

# name, collection, mask, poisson distance (0 = random), density /m^2, scale, rotation, sink, seed
LAYERS = [
    ("Trees", groups["world trees"], "trees", 6.0, 0.02, (0.75, 1.25), (0.06, 0.06, math.tau), 0.0, 1),
    ("Firs", groups["world firs"], "firs", 4.5, 0.03, (0.7, 1.3), (0.04, 0.04, math.tau), 0.0, 2),
    ("Saplings", bpy.data.collections["2"], "understory", 0.0, 0.004, (2.0, 4.0), (0.1, 0.1, math.tau), 0.0, 3),
    ("Bushes", bpy.data.collections["plants"], "bushes", 0.0, 0.05, (1.4, 2.6), (0.1, 0.1, math.tau), 0.0, 4),
    ("Grass", bpy.data.collections["grass"], "grass", 0.0, 0.4, (1.0, 1.7), (0.08, 0.08, math.tau), 0.0, 5),
    ("Flowers", bpy.data.collections["flowers"], "flowers", 0.0, 0.25, (0.8, 1.15), (0.12, 0.12, math.tau), 0.0, 6),
    ("Rocks", bpy.data.collections["rocks"], "rocks", 0.0, 0.0035, (0.8, 3.5), (math.tau, math.tau, math.tau), 0.12, 7),
    ("Boulders", bpy.data.collections["rocks"], "boulders", 22.0, 0.003, (4.0, 14.0), (math.tau, math.tau, math.tau), 0.18, 8),
    ("Logs", groups["world logs"], "understory", 0.0, 0.0006, (0.8, 1.2), (0.0, 0.0, math.tau), 0.08, 9),
]
if FOREST:  # (poisson distance, density) per layer: trees close together, a full understory
    DENSE = {"Trees": (4.0, 0.06), "Firs": (3.5, 0.05), "Saplings": (0.0, 0.015), "Bushes": (0.0, 0.12),
             "Grass": (0.0, 0.6), "Logs": (0.0, 0.002), "Boulders": (14.0, 0.002)}
    LAYERS = [(l[0], l[1], l[2]) + DENSE.get(l[0], l[3:5]) + l[5:] for l in LAYERS]

for li, (name, coll, mask, dist, density, scale, rot, sink, seed) in enumerate(LAYERS):
    panel = iface.new_panel(name)
    sock(f"{name} Density", "NodeSocketFloat", density, 0.0, 10.0, panel)
    sock(f"{name} Scale Min", "NodeSocketFloat", scale[0], 0.0, 100.0, panel)
    sock(f"{name} Scale Max", "NodeSocketFloat", scale[1], 0.0, 100.0, panel)
    sock(f"{name} Seed", "NodeSocketInt", seed, parent=panel)
    y = 900 - li * 420
    x = -900
    g = nodes.new("NodeGroupInput")
    g.location = (x - 400, y)
    attr = nodes.new("GeometryNodeInputNamedAttribute")
    attr.data_type = "FLOAT"
    attr.inputs["Name"].default_value = mask
    attr.location = (x - 400, y - 200)
    where = attr.outputs["Attribute"]
    if name in NEAR_LAYERS:
        where = math_node("MULTIPLY", where, near, (x - 300, y - 300))
    dens = math_node("MULTIPLY", g.outputs[f"{name} Density"], gmul, (x - 200, y + 100))
    dist_node = nodes.new("GeometryNodeDistributePointsOnFaces")
    dist_node.location = (x, y)
    links.new(g.outputs["Geometry"], dist_node.inputs["Mesh"])
    links.new(g.outputs[f"{name} Seed"], dist_node.inputs["Seed"])
    if dist > 0:
        dist_node.distribute_method = "POISSON"
        dist_node.inputs["Distance Min"].default_value = dist
        links.new(dens, dist_node.inputs["Density Max"])
        links.new(math_node("MULTIPLY", where, vpf, (x - 200, y - 150)),
                  dist_node.inputs["Density Factor"])
    else:
        d = math_node("MULTIPLY", dens, vpf, (x - 200, y - 50))
        links.new(math_node("MULTIPLY", d, where, (x - 200, y - 200)), dist_node.inputs["Density"])

    rv = nodes.new("FunctionNodeRandomValue")
    rv.data_type = "FLOAT_VECTOR"
    rv.inputs["Max"].default_value = rot
    rv.inputs["Seed"].default_value = seed * 13 + 1
    rv.location = (x + 200, y - 200)
    sv = nodes.new("FunctionNodeRandomValue")
    sv.data_type = "FLOAT"
    links.new(g.outputs[f"{name} Scale Min"], sv.inputs["Min"])
    links.new(g.outputs[f"{name} Scale Max"], sv.inputs["Max"])
    sv.inputs["Seed"].default_value = seed * 13 + 2
    sv.location = (x + 200, y - 350)
    iv = nodes.new("FunctionNodeRandomValue")
    iv.data_type = "INT"
    iv.inputs["Min"].default_value = 0
    iv.inputs["Max"].default_value = 9999
    iv.inputs["Seed"].default_value = seed * 13 + 3
    iv.location = (x + 200, y - 500)
    ci_node = nodes.new("GeometryNodeCollectionInfo")
    ci_node.inputs["Collection"].default_value = coll
    ci_node.inputs["Separate Children"].default_value = True
    ci_node.inputs["Reset Children"].default_value = True
    ci_node.location = (x + 200, y + 200)
    inst = nodes.new("GeometryNodeInstanceOnPoints")
    inst.location = (x + 450, y)
    links.new(dist_node.outputs["Points"], inst.inputs["Points"])
    links.new(ci_node.outputs[0], inst.inputs["Instance"])
    inst.inputs["Pick Instance"].default_value = True
    links.new(iv.outputs[0], inst.inputs["Instance Index"])
    links.new(rv.outputs[0], inst.inputs["Rotation"])
    links.new(sv.outputs[0], inst.inputs["Scale"])
    last = inst.outputs[0]
    if sink:
        tr = nodes.new("GeometryNodeTranslateInstances")
        tr.location = (x + 650, y)
        tr.inputs["Translation"].default_value = (0, 0, -sink)
        tr.inputs["Local Space"].default_value = True
        links.new(last, tr.inputs["Instances"])
        last = tr.outputs[0]
    links.new(last, join.inputs[0])

mod = terrain.modifiers.new("World Scatter", "NODES")
mod.node_group = ng

# ---- scene: hide the tutorial label, cameras, long view distances

label = bpy.data.objects.get("Text.001")
if label:
    label.hide_viewport = label.hide_render = True
    label.hide_set(True)


def camera(name, loc, target, lens):
    cam = bpy.data.cameras.new(name)
    cam.lens = lens
    cam.clip_start, cam.clip_end = 0.1, 8000.0
    ob = bpy.data.objects.new(name, cam)
    ob.location = loc
    ob.rotation_euler = (Vector(target) - Vector(loc)).to_track_quat("-Z", "Y").to_euler()
    world_coll.objects.link(ob)
    return ob


def ground(x, y):
    i = int(round((y + HALF) / (2 * HALF) * CELLS)) * n + int(round((x + HALF) / (2 * HALF) * CELLS))
    return float(pz[i])


overview = camera("World Overview", (-760, -880, ground(-760, -880) + 230), (120, 160, 20), 24)
explorer = camera("World Explorer", (70, -95, ground(70, -95) + 1.7), (-20, 60, ground(-20, 60) + 4), 28)
if FOREST:  # under the trees, looking out into the clearing
    overview.location = (-300, -340, ground(-300, -340) + 90)
    explorer.location = (34, -52, ground(34, -52) + 1.7)
    explorer.rotation_euler = (Vector((0, 0, ground(0, 0) + 2.5)) - explorer.location).to_track_quat("-Z", "Y").to_euler()
scene.camera = explorer  # (the active camera also centres the grass detail range)
for cam_name in ("Camera",):
    if cam_name in bpy.data.cameras:
        bpy.data.cameras[cam_name].clip_end = max(bpy.data.cameras[cam_name].clip_end, 8000.0)
for screen in bpy.data.screens:
    for area in screen.areas:
        for space in area.spaces:
            if space.type == "VIEW_3D":
                space.clip_start, space.clip_end = 0.1, 20000.0

bpy.ops.wm.save_as_mainfile(filepath=out, compress=True)
print(f"saved {out}")
