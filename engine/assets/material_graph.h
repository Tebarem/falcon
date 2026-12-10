#pragma once

// Procedural materials (.fmatgraph): a node graph that makes a material's maps the way Material
// Maker does (generators, filters, colour and blend nodes), evaluated on the CPU into float images
// and exported as PNGs plus a .fmat (assets/material_asset.h). The editor's Material graph tab and
// `falcon matgraph` (assets/material_graph_cli.h) both use this file.
//
//   {"format": 1, "name": "Brick Wall", "size": 1024, "seed": 0,
//    "nodes": [{"id": "n1", "type": "bricks", "at": [40, 40], "params": {"columns": 4, "rows": 8}},
//              {"id": "n2", "type": "perlin", "at": [40, 240], "params": {"cells": 8}},
//              {"id": "n3", "type": "ramp", "at": [260, 40],
//               "params": {"stops": [[0, 0.2, 0.15, 0.1], [1, 0.6, 0.3, 0.2]]}},
//              {"id": "out", "type": "output", "at": [500, 40]}],
//    "links": [{"from": "n1", "out": "value", "to": "n3", "in": "in"},
//              {"from": "n3", "out": "color", "to": "out", "in": "baseColor"}],
//    "material": {"roughness": 0.9, "metallic": 0, "alpha": "opaque", "size": [1, 0.5]}}
//
// Nodes: "id" is unique in the graph ("n1", any string); "type" is a name of the node library
// (nodeLibrary() below, or `falcon matgraph nodes`); "at" is where the editor draws it (optional);
// "params" holds the node's parameters by name (missing ones take their defaults; an unknown name,
// a wrong type or a value out of range is an error). A parameter's type: a number, an integer
// (whole numbers only), a bool, a choice (one of its listed names, as a string), a colour
// ([r, g, b, a], linear; [r, g, b] is opaque) or stops (a list of [position, r, g, b(, a)], the
// positions 0..1, sorted by the evaluator).
//
// Links: "from" and "out" name the node and its output port, "to" and "in" the node and its input
// port. An input takes one link. A required input (a filter's "in") must be linked. Links make a
// graph, which must not have cycles.
//
// Values: an image has 1 channel (a value: a mask, a height, a roughness) or 4 (a colour, RGBA, linear).
// An input takes either: a colour into a value is its luminance (0.2126 R + 0.7152 G + 0.0722 B), a
// value into a colour is grey (R = G = B, alpha 1). Output ports say which they make; "as input"
// ports keep the channels of the input they filter.
//
// The output node ("output", at most one) has the material's inputs: baseColor (colour), normal
// (colour, a tangent-space normal in [0, 1] as in the library's OpenGL normal maps), metallic,
// roughness, occlusion and height (values), emissive (colour). An unconnected input is not a map:
// the .fmat keeps the material's factor for it. The constant that render shows for it: baseColor and
// emissive the "material" colours, metallic and roughness its values, occlusion 1, height 0.5, normal flat.
//
// "material": the .fmat's factor fields: baseColor, metallic, roughness, emissive,
// emissiveStrength, normalScale, occlusionStrength, alpha, alphaCutoff, doubleSided, size,
// parallax. "size" is the graph's pixel size (the image's side, 8..4096; any size tiles).
//
// Every generator tiles: its image wraps at the edges (a value at x = 0 follows x = size - 1),
// so one repeat of the map has no seam. Results depend only on the graph, its seed and size: the
// same bits on any number of threads, so exports are reproducible.
//
// Export (exportMaterialGraph): <base>_baseColor.png (8-bit sRGB), <base>_normal.png,
// <base>_metallicRoughness.png (G roughness, B metallic, R 1), <base>_occlusion.png,
// <base>_height.png (8-bit: the PNG writer has no 16-bit greyscale), <base>_emissive.png (sRGB; the
// .fmat has no emissive texture slot, so it is written but not referenced), and <base>.fmat, whose
// texture paths are project-relative (a project.falcon above the folder) or relative to the folder.
// Values outside 0..1 are clamped when written.

#include "assets/material_asset.h"
#include "core/json.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace fx::matgraph {

// ---- The node library (the same table the editor lists).

enum class ParamType : uint8_t { Number, Int, Bool, Choice, Color, Stops };

struct ParamSpec {
    const char* name;
    ParamType type;
    float def[4];       // Number, Int, Bool (0 or 1), Choice (the index into `choices`): def[0]; Color: rgba
    float min, max;     // Number and Int: the range (inclusive)
    const char* choices;  // Choice: "a|b|c"; nullptr otherwise
};

struct PortSpec {
    const char* name;
    uint8_t channels;  // 1: a value, 4: a colour, 0: as its input (an output) or either (an input)
    bool required;     // (inputs) a graph with this input unlinked is an error
};

struct NodeSpec {
    const char* type;      // the name in a graph: "perlin"
    const char* category;  // "generator", "filter", "colour", "math", "output"
    const char* label;     // "Perlin noise"
    const char* summary;   // one line
    std::span<const PortSpec> inputs;
    std::span<const PortSpec> outputs;
    std::span<const ParamSpec> params;
};

// Every node type, in the order the editor lists them.
std::span<const NodeSpec> nodeLibrary();
// The node type's entry, nullptr when there is no such type.
const NodeSpec* findNodeSpec(std::string_view type);

// ---- The document (what the file says; what the editor edits).

struct MaterialGraphNode {
    std::string id;
    std::string type;
    float at[2] = {0.0f, 0.0f};
    Json params = Json::makeObject();  // the parameters as written (an object; may be empty)
};

struct MaterialGraphLink {
    std::string from, out, to, in;
};

struct MaterialGraphDoc {
    std::string name;
    int size = 1024;
    uint32_t seed = 0;
    std::vector<MaterialGraphNode> nodes;
    std::vector<MaterialGraphLink> links;
    MaterialAsset material;  // the .fmat factor fields (its textures are not in a graph)
};

// The .fmatgraph text of a document (pretty-printed JSON, format 1).
std::string writeMaterialGraph(const MaterialGraphDoc& doc);

// ---- Compiling: the text (or a document the editor made) into a checked plan.

struct MaterialGraphError {
    std::string node;  // the node's id; empty: the graph as a whole (or the file's JSON)
    std::string text;  // "unknown node type 'perln'", "input 'in' is not linked", ...
};

class CompiledMaterialGraph;  // (material_graph.cpp)

struct MaterialGraphResult {
    MaterialGraphDoc doc;                               // as read (defaults filled in where the file had none)
    std::vector<MaterialGraphError> errors;             // empty: the plan is usable
    std::shared_ptr<const CompiledMaterialGraph> plan;  // null when there are errors
    bool ok() const { return errors.empty() && plan; }
};

// Parses and checks a .fmatgraph text. Never throws: JSON errors, unknown types, bad links, cycles
// and bad parameters are all returned in `errors`, each under the node it is about.
MaterialGraphResult compileMaterialGraph(std::string_view text);
MaterialGraphResult compileMaterialGraph(const MaterialGraphDoc& doc);

// ---- Evaluating.

// A float image, row by row from the top (pixel (x, y) is at (y * size + x) * channels).
struct Image {
    int size = 0;
    int channels = 0;  // 1 or 4
    std::vector<float> px;
    float value(int x, int y) const;  // the first channel (a colour's red)
};

// The maps' slots, in the order of the output node's inputs.
enum class MapSlot : uint8_t { BaseColor, Normal, Metallic, Roughness, Occlusion, Height, Emissive, Count };
inline constexpr uint32_t kAllMaps = (1u << uint32_t(MapSlot::Count)) - 1;
const char* mapSlotName(MapSlot slot);  // "baseColor", "normal", ...

struct EvalSettings {
    int size = 0;                      // 0: the graph's size
    std::optional<uint32_t> seed;      // unset: the graph's seed
    bool serial = false;               // true: on this thread alone (else the job system's threads)
};

struct MaterialMaps {
    int size = 0;
    std::array<Image, size_t(MapSlot::Count)> maps;  // the wanted ones (others are empty)
    std::array<bool, size_t(MapSlot::Count)> connected{};  // false: the .fmat factor (maps: constant)
};

// The output node's maps at the settings' size, only the slots in `slotMask` (bit per MapSlot).
// False with `error` when the graph has errors or no output node.
bool evaluateMaterialGraph(const MaterialGraphResult& graph, const EvalSettings& settings, MaterialMaps& out,
                           std::string& error, uint32_t slotMask = kAllMaps);

// One output port of one node (the editor's thumbnails: only the nodes it needs run).
bool evaluateNodeOutput(const MaterialGraphResult& graph, std::string_view nodeId, std::string_view port,
                        const EvalSettings& settings, Image& out, std::string& error);

// ---- Images.

// The encoding a map is written with: baseColor and emissive are sRGB (colours), the rest linear.
enum class MapEncoding : uint8_t { Srgb, Linear };
MapEncoding mapEncoding(MapSlot slot);

// An 8-bit PNG (1 channel: grey; 4: RGBA). Values are clamped to 0..1 first.
bool writeImagePng(const Image& image, MapEncoding encoding, const std::string& path, std::string& error);

// Writes the maps and <baseName>.fmat into outDir (created if missing); `written` gets the paths.
bool exportMaterialGraph(const MaterialGraphResult& graph, const std::string& outDir, const std::string& baseName,
                         const EvalSettings& settings, std::vector<std::string>* written, std::string& error);

}  // namespace fx::matgraph
