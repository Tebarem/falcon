# Procedural materials

A procedural material is a node graph (a `.fmatgraph` file) that makes a material's maps the way
Material Maker does: generators (noise, bricks, shapes), filters (levels, blur, warp, normals from a
height), colour nodes and blends. The graph is evaluated on the CPU into float images, written as PNGs,
and exported with a `.fmat` (the same material file the editor uses), so a generated material is
used like any other.

The format, the node library and the evaluator are in `engine/assets/material_graph.h`; the command
line is `engine/assets/material_graph_cli.h`. The editor's graph tab uses the same API.

## A graph

```json
{
  "format": 1, "name": "Brick Wall", "size": 1024, "seed": 7,
  "nodes": [
    {"id": "bricks", "type": "bricks", "at": [0, 0], "params": {"columns": 4, "rows": 8}},
    {"id": "colour", "type": "ramp", "at": [260, 0],
     "params": {"stops": [[0, 0.45, 0.12, 0.07], [1, 0.72, 0.3, 0.18]]}},
    {"id": "out", "type": "output", "at": [520, 0]}
  ],
  "links": [
    {"from": "bricks", "out": "value", "to": "colour", "in": "in"},
    {"from": "colour", "out": "color", "to": "out", "in": "baseColor"}
  ],
  "material": {"metallic": 0, "roughness": 0.9, "alpha": "opaque", "size": [1, 0.5]}
}
```

- `size` is the map's side in pixels (8 to 4096). Any size tiles, and the look doesn't change with it
  (blur radii and normal strengths are scaled to the size).
- `seed` changes the random parts (noise, the bricks' variation, the Voronoi cells).
- A node's `params` are optional; a missing one takes its default. An unknown name, a wrong type or a
  value out of range is an error. Colours are `[r, g, b, a]` (linear); a stop is `[position, r, g, b]`
  or with an alpha.
- A link takes an output port (`out`) of one node into an input port (`in`) of another. An input takes
  one link; a required input (a filter's `in`) must be linked; the graph must not have a cycle.

## Values and channels

An image is a value (one channel: a mask, a height, a roughness) or a colour (RGBA, linear). A colour
into a value input is its luminance; a value into a colour input is grey. Output ports say what they
make: `colour`, `value`, or "as input" for a filter, which keeps the channels of its input.

## The output node

`output` (one per graph) has the material's maps as inputs:

| input | kind | written as |
|---|---|---|
| `baseColor` | colour | `<base>_baseColor.png`, sRGB |
| `normal` | colour | `<base>_normal.png`: a tangent-space normal, OpenGL convention, in 0..1 |
| `metallic`, `roughness` | value | packed into `<base>_metallicRoughness.png` (G roughness, B metallic) |
| `occlusion` | value | `<base>_occlusion.png` |
| `height` | value | `<base>_height.png` (8-bit: the PNG writer has no 16-bit greyscale) |
| `emissive` | colour | `<base>_emissive.png`, sRGB (the `.fmat` has no emissive texture slot yet, so it is not referenced) |

An unconnected input is not a map: the `.fmat` keeps the material's factor for it (`baseColor`,
`metallic` and `roughness` from the graph's `material`, `occlusion` 1, `height` 0.5, `normal` flat).
The `render` command shows that constant for an unconnected slot; `export` writes no map for it.

The `material` object holds the `.fmat` factor fields: `baseColor`, `metallic`, `roughness`,
`emissive`, `emissiveStrength`, `normalScale`, `occlusionStrength`, `alpha`, `alphaCutoff`,
`doubleSided`, `size` (metres per repeat) and `parallax`.

## The node library

`falcon matgraph nodes` lists every node with its ports and parameters (`--json` for the editor's
use). The types:

**Generators** (all tile: the value at the left edge follows the right edge, the top the bottom)

- `uniform`: `color`
- `perlin`: `cells`. `fbm`: `cells`, `octaves`, `gain`
- `voronoi`: `cells`, `mode` (`f1` distance, `edges`, `random`)
- `white`: a random value per pixel
- `gradient`: `angle`, `repeats`, `wave` (`triangle` or `sine`)
- `radial`: `x`, `y`, `radius`
- `bricks`: `columns`, `rows` (rounded up to even), `mortar`, `offset` (running bond), `variation`,
  `mortarValue`. Outputs `value` and `mask` (1 on the bricks)
- `checker`: `columns`, `rows` (rounded up to even), `softness`
- `circle`: `x`, `y`, `radius`, `softness`. `polygon`: `x`, `y`, `radius`, `sides` (3 to 16),
  `rotation`, `softness`

**Filters**

- `levels`: `inLow`, `inHigh`, `gamma`, `outLow`, `outHigh`
- `invert`
- `blur`: `radius` (in 1/1024 of the size; a box blur, twice, wrapping)
- `warp`: `in`, `map` (optional); `strength`. The map's red and green (or its value) shift the input
- `transform`: `offsetX`, `offsetY` (a fraction of the image), `scaleX`, `scaleY` (2: the pattern twice
  as big), `rotate` (degrees)
- `normal_from_height`: `height` to `normal`; `strength` (a slope per unit of the size)
- `ambient_occlusion`: `height` to `value`; `radius`, `strength`. A simple estimate: crevices darken

**Colour**

- `ramp` (a gradient map): `in` to `color`; `stops`
- `hsv`: `hue` (degrees), `saturation`, `brightness`
- `grayscale`: the luminance as a value
- `split`: `r`, `g`, `b`, `a` as values. `combine`: `r`, `g`, `b`, `a` to a colour (missing: 0, 0, 0, 1)

**Math and blend**

- `blend`: `a`, `b`, `mask` (optional); `mode` (`normal`, `multiply`, `add`, `subtract`, `overlay`,
  `screen`, `min`, `max`); `opacity`
- `math`: `a`, `b` (or the parameter `b`); `op` (`add`, `subtract`, `multiply`, `divide`, `min`, `max`,
  `power`, `modulo`, `abs`, `sine` = 0.5 + 0.5 sin(2 pi a))
- `clamp`: `min`, `max`
- `mix`: `a`, `b`, `t` (a mask, optional); `factor` when `t` is not linked

## Exporting

```
falcon matgraph export content/library/Procedural/brick_wall.fmatgraph out/brick --name brick --size 1024
```

writes `brick_baseColor.png`, `brick_normal.png`, `brick_metallicRoughness.png`, `brick_occlusion.png`,
`brick_height.png`, `brick_emissive.png` (for the connected maps) and `brick.fmat`. The `.fmat`'s texture
paths are relative to the project (the folder with a `project.falcon` above the output) or, outside a
project, to the output folder.

## The command line

```
falcon matgraph render <g.fmatgraph> <out.png> [--output slot | --node id [--port out]] [--size N] [--seed S]
falcon matgraph export <g.fmatgraph> <outDir> [--name base] [--size N] [--seed S]
falcon matgraph info <g.fmatgraph>        nodes, what the output node links, errors
falcon matgraph nodes [--json]            the node library
falcon matgraph selftest                  the library's unit checks
```

`render` writes the output node's map (`baseColor` by default; `--output` takes `normal`, `metallic`,
`roughness`, `occlusion`, `height` or `emissive`), or one node's output with `--node`. `--threads 1`
evaluates on one thread; the result is the same bits on any number of threads.

Exit codes: 0 ok; 1 graph errors, printed one per line as `node <id>: <text>` (`graph: <text>` for the
whole graph), or a failed write; 2 bad usage or an unreadable file.

## Determinism and tests

A graph, its seed and its size give the same bits every time, on any number of threads: each row is
computed alone, the noise is integer hashing, and nothing is shared between rows. The tests in
`runtime/CMakeLists.txt` (`matgraph_*`) need no GPU. They check the library's unit cases and the wrap of
each continuous generator, compare renders on one thread and on the job system pixel for pixel, export
the three samples in `content/library/Procedural/`, and refuse the broken graphs in
`runtime/tests/matgraph/`.

## Limits

- Evaluation runs on the CPU, one node after another (each node's rows on the job system); its cost
  grows with the size and with the blur radii.
- No scratches, curvature or edge-detect nodes yet.
- The `.fmat` has no emissive texture slot, so the emissive map is written but not referenced.
- Heights are 8-bit PNGs.
