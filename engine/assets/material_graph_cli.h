#pragma once

// `falcon matgraph`: procedural materials (.fmatgraph, assets/material_graph.h) from the command line.
//
//   falcon matgraph render <g.fmatgraph> <out.png> [--output slot | --node id [--port out]]
//                          [--size N] [--seed S] [--threads N]
//       the output node's map (baseColor by default; slot: baseColor, normal, metallic, roughness,
//       occlusion, height, emissive), or one node's output port. A colour is written sRGB, a value
//       linear (the maps' encodings: assets/material_graph.h)
//   falcon matgraph export <g.fmatgraph> <outDir> [--name base] [--size N] [--seed S] [--threads N]
//       the maps and <base>.fmat (default base: the graph's file name)
//   falcon matgraph info <g.fmatgraph>        the nodes, what the output node links, the errors
//   falcon matgraph nodes [--json]            the node library
//   falcon matgraph selftest                  the library's unit checks (no GPU, no files)
//
// --threads 1 evaluates on one thread (the bits are the same on any count: the determinism test).
// Exit codes: 0 ok, 1 graph errors (printed as "node <id>: <text>", "graph: <text>" for the whole
// graph) or a failed write, 2 bad usage or an unreadable file.

namespace fx::matgraph {

// argv[1] is "matgraph".
int matgraphMain(int argc, char** argv);

}  // namespace fx::matgraph
