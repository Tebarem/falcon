#include "assets/material_graph_cli.h"

#include "assets/material_graph.h"
#include "core/dmath.h"
#include "core/jobs.h"
#include "core/json.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <vector>

namespace fx::matgraph {

namespace {

constexpr const char* kUsage =
    "usage: falcon matgraph render <g.fmatgraph> <out.png> [--output slot | --node id [--port out]]\n"
    "                              [--size N] [--seed S] [--threads N]\n"
    "       falcon matgraph export <g.fmatgraph> <outDir> [--name base] [--size N] [--seed S] [--threads N]\n"
    "       falcon matgraph info <g.fmatgraph>\n"
    "       falcon matgraph nodes [--json]\n"
    "       falcon matgraph selftest\n";

struct Args {
    std::vector<std::string> positional;
    std::map<std::string, std::string> options;  // "--size" -> "512"
    bool json = false;
};

// The options that take a value; anything else starting with -- is a usage error.
bool parseArgs(int argc, char** argv, Args& out, std::string& error)
{
    static const char* const kValued[] = {"--output", "--node", "--port", "--size", "--seed", "--name", "--threads"};
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--json") {
            out.json = true;
            continue;
        }
        if (a.rfind("--", 0) != 0) {
            out.positional.push_back(a);
            continue;
        }
        bool valued = false;
        for (const char* v : kValued)
            valued = valued || a == v;
        if (!valued) {
            error = "unknown option " + a;
            return false;
        }
        if (i + 1 >= argc) {
            error = a + " needs a value";
            return false;
        }
        out.options[a] = argv[++i];
    }
    return true;
}

// A whole number option (absent: `value` kept). False with `error` when it is not one in range.
bool wholeOption(const Args& a, const char* name, long long lo, long long hi, long long& value, std::string& error)
{
    const auto it = a.options.find(name);
    if (it == a.options.end())
        return true;
    char* end = nullptr;
    const long long v = std::strtoll(it->second.c_str(), &end, 10);
    if (it->second.empty() || *end != '\0' || v < lo || v > hi) {
        error = std::string(name) + " must be a whole number from " + std::to_string(lo) + " to " + std::to_string(hi);
        return false;
    }
    value = v;
    return true;
}

bool readFile(const std::string& path, std::string& text)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::ostringstream buf;
    buf << in.rdbuf();
    text = buf.str();
    return true;
}

void printErrors(const std::vector<MaterialGraphError>& errors)
{
    for (const MaterialGraphError& e : errors) {
        if (e.node.empty())
            std::fprintf(stderr, "graph: %s\n", e.text.c_str());
        else
            std::fprintf(stderr, "node %s: %s\n", e.node.c_str(), e.text.c_str());
    }
}

// Reads and compiles a graph. 0: ok; 1: graph errors (printed); 2: unreadable.
int loadGraph(const std::string& path, MaterialGraphResult& graph)
{
    std::string text;
    if (!readFile(path, text)) {
        std::fprintf(stderr, "falcon matgraph: cannot read %s\n", path.c_str());
        return 2;
    }
    graph = compileMaterialGraph(text);
    if (!graph.ok()) {
        printErrors(graph.errors);
        return 1;
    }
    return 0;
}

// The evaluation options: --size, --seed, --threads (1: this thread alone; more: the job system).
bool evalSettings(const Args& a, EvalSettings& s, std::string& error)
{
    long long size = 0, seed = -1, threads = 0;
    if (!wholeOption(a, "--size", 8, 4096, size, error) || !wholeOption(a, "--seed", 0, 4294967295LL, seed, error) ||
        !wholeOption(a, "--threads", 1, 256, threads, error))
        return false;
    s.size = int(size);
    if (seed >= 0)
        s.seed = uint32_t(seed);
    if (threads > 0) {
        s.serial = threads == 1;
        if (!s.serial)
            jobs::init(uint32_t(threads));
    }
    return true;
}

int cmdNodes(const Args& a)
{
    if (a.json) {
        Json list;
        list.type = Json::Type::Array;
        for (const NodeSpec& n : nodeLibrary()) {
            Json o = Json::makeObject();
            o.set("type", Json::makeString(n.type));
            o.set("category", Json::makeString(n.category));
            o.set("label", Json::makeString(n.label));
            o.set("summary", Json::makeString(n.summary));
            static const char* const kTypes[] = {"number", "int", "bool", "choice", "color", "stops"};
            Json ins, outs, params;
            ins.type = outs.type = params.type = Json::Type::Array;
            for (const PortSpec& p : n.inputs) {
                Json port = Json::makeObject();
                port.set("name", Json::makeString(p.name));
                port.set("channels", Json::makeNumber(p.channels));
                port.set("required", Json::makeBool(p.required));
                ins.array.push_back(port);
            }
            for (const PortSpec& p : n.outputs) {
                Json port = Json::makeObject();
                port.set("name", Json::makeString(p.name));
                port.set("channels", Json::makeNumber(p.channels));
                outs.array.push_back(port);
            }
            for (const ParamSpec& p : n.params) {
                Json param = Json::makeObject();
                param.set("name", Json::makeString(p.name));
                param.set("type", Json::makeString(kTypes[size_t(p.type)]));
                if (p.type == ParamType::Color) {
                    Json def;
                    def.type = Json::Type::Array;
                    for (const float c : p.def)
                        def.array.push_back(Json::makeNumber(c));
                    param.set("default", def);
                } else if (p.type != ParamType::Stops) {
                    param.set("default", Json::makeNumber(p.def[0]));
                }
                if (p.type == ParamType::Number || p.type == ParamType::Int) {
                    param.set("min", Json::makeNumber(p.min));
                    param.set("max", Json::makeNumber(p.max));
                }
                if (p.choices)
                    param.set("choices", Json::makeString(p.choices));
                params.array.push_back(param);
            }
            o.set("inputs", ins);
            o.set("outputs", outs);
            o.set("params", params);
            list.array.push_back(o);
        }
        std::printf("%s\n", list.dump(2).c_str());
        return 0;
    }
    static const char* const kTypes[] = {"number", "int", "bool", "choice", "color", "stops"};
    for (const NodeSpec& n : nodeLibrary()) {
        std::printf("%-18s %-10s %s: %s\n", n.type, n.category, n.label, n.summary);
        std::printf("    inputs:");
        for (const PortSpec& p : n.inputs)
            std::printf(" %s%s", p.name, p.required ? "" : "?");
        std::printf("%s\n    outputs:", n.inputs.empty() ? " -" : "");
        for (const PortSpec& p : n.outputs)
            std::printf(" %s(%s)", p.name, p.channels == 4 ? "colour" : p.channels == 1 ? "value" : "as input");
        std::printf("%s\n", n.outputs.empty() ? " -" : "");
        for (const ParamSpec& p : n.params) {
            std::printf("    %s %s", p.name, kTypes[size_t(p.type)]);
            if (p.type == ParamType::Choice)
                std::printf(" [%s]", p.choices);
            else if (p.type == ParamType::Number || p.type == ParamType::Int)
                std::printf(" %g [%g, %g]", double(p.def[0]), double(p.min), double(p.max));
            std::printf("\n");
        }
    }
    return 0;
}

int cmdInfo(const Args& a)
{
    if (a.positional.size() != 1) {
        std::fputs(kUsage, stderr);
        return 2;
    }
    std::string text;
    if (!readFile(a.positional[0], text)) {
        std::fprintf(stderr, "falcon matgraph: cannot read %s\n", a.positional[0].c_str());
        return 2;
    }
    const MaterialGraphResult graph = compileMaterialGraph(text);
    const MaterialGraphDoc& doc = graph.doc;
    std::printf("name: %s\nsize: %d, seed: %u\nnodes: %zu, links: %zu\n", doc.name.c_str(), doc.size, doc.seed,
                doc.nodes.size(), doc.links.size());
    for (const MaterialGraphNode& n : doc.nodes)
        std::printf("  %s: %s\n", n.id.c_str(), n.type.c_str());
    std::printf("outputs:\n");
    for (size_t slot = 0; slot < size_t(MapSlot::Count); ++slot) {
        const char* name = mapSlotName(MapSlot(slot));
        std::string from = "not linked (the material's factor)";
        for (const MaterialGraphLink& l : doc.links) {
            if (l.in != name)
                continue;
            for (const MaterialGraphNode& n : doc.nodes)
                if (n.id == l.to && n.type == "output")
                    from = l.from + "." + l.out;
        }
        std::printf("  %s: %s\n", name, from.c_str());
    }
    printErrors(graph.errors);
    return graph.ok() ? 0 : 1;
}

int cmdRender(const Args& a)
{
    if (a.positional.size() != 2 || (a.options.count("--output") && a.options.count("--node")) ||
        (a.options.count("--port") && !a.options.count("--node"))) {
        std::fputs(kUsage, stderr);
        return 2;
    }
    MaterialGraphResult graph;
    if (const int rc = loadGraph(a.positional[0], graph); rc != 0)
        return rc;
    EvalSettings settings;
    std::string error;
    if (!evalSettings(a, settings, error)) {
        std::fprintf(stderr, "falcon matgraph: %s\n", error.c_str());
        return 2;
    }
    Image image;
    MapEncoding encoding = MapEncoding::Linear;
    if (a.options.count("--node")) {
        const auto port = a.options.count("--port") ? a.options.at("--port") : std::string();
        if (!evaluateNodeOutput(graph, a.options.at("--node"), port, settings, image, error)) {
            std::fprintf(stderr, "falcon matgraph: %s\n", error.c_str());
            return 1;
        }
        encoding = image.channels == 4 ? MapEncoding::Srgb : MapEncoding::Linear;
    } else {
        const std::string want = a.options.count("--output") ? a.options.at("--output") : "baseColor";
        int slot = -1;
        for (size_t s = 0; s < size_t(MapSlot::Count); ++s)
            if (want == mapSlotName(MapSlot(s)))
                slot = int(s);
        if (slot < 0) {
            std::fprintf(stderr, "falcon matgraph: --output must be one of baseColor, normal, metallic, roughness, "
                                 "occlusion, height, emissive\n");
            return 2;
        }
        MaterialMaps maps;
        if (!evaluateMaterialGraph(graph, settings, maps, error, 1u << unsigned(slot))) {
            std::fprintf(stderr, "falcon matgraph: %s\n", error.c_str());
            return 1;
        }
        image = std::move(maps.maps[size_t(slot)]);
        encoding = mapEncoding(MapSlot(slot));
    }
    if (!writeImagePng(image, encoding, a.positional[1], error)) {
        std::fprintf(stderr, "falcon matgraph: %s\n", error.c_str());
        return 1;
    }
    std::printf("wrote %s (%dx%d)\n", a.positional[1].c_str(), image.size, image.size);
    return 0;
}

int cmdExport(const Args& a)
{
    if (a.positional.size() != 2) {
        std::fputs(kUsage, stderr);
        return 2;
    }
    MaterialGraphResult graph;
    if (const int rc = loadGraph(a.positional[0], graph); rc != 0)
        return rc;
    EvalSettings settings;
    std::string error;
    if (!evalSettings(a, settings, error)) {
        std::fprintf(stderr, "falcon matgraph: %s\n", error.c_str());
        return 2;
    }
    const std::string base = a.options.count("--name")
                                 ? a.options.at("--name")
                                 : std::filesystem::path(a.positional[0]).stem().string();
    std::vector<std::string> written;
    if (!exportMaterialGraph(graph, a.positional[1], base, settings, &written, error)) {
        std::fprintf(stderr, "falcon matgraph: %s\n", error.c_str());
        return 1;
    }
    for (const std::string& path : written)
        std::printf("wrote %s\n", path.c_str());
    return 0;
}

// ---- The unit checks (selftest).

struct Checks {
    int failed = 0;
    void check(const char* name, bool ok, const std::string& detail = {})
    {
        std::printf("%s %s%s%s\n", ok ? "ok" : "FAILED", name, detail.empty() ? "" : ": ", detail.c_str());
        failed += ok ? 0 : 1;
    }
};

// A graph text with the given nodes and links (JSON fragments).
std::string graphText(const char* nodes, const char* links = "[]")
{
    return std::string(R"({"format": 1, "size": 64, "nodes": )") + nodes + R"(, "links": )" + links + "}";
}

// The output port of a node at `size`.
bool evalPort(const std::string& text, const char* node, const char* port, int size, bool serial, Image& out,
              std::string& error)
{
    const MaterialGraphResult graph = compileMaterialGraph(text);
    if (!graph.ok()) {
        error = graph.errors.front().text;
        return false;
    }
    EvalSettings s;
    s.size = size;
    s.serial = serial;
    return evaluateNodeOutput(graph, node, port, s, out, error);
}

// A tiling image has no jump across its wrap: the largest step between neighbours across the left and
// right edges (and the top and bottom) is about the largest step inside (a broken wrap jumps by a
// fraction of the range, far more than a few times the inside's steps).
bool seamless(const Image& im)
{
    const int n = im.size;
    float inner = 0.0f, seam = 0.0f;
    for (int y = 0; y < n; ++y) {
        for (int x = 0; x + 1 < n; ++x)
            inner = std::max(inner, std::fabs(im.value(x + 1, y) - im.value(x, y)));
        seam = std::max(seam, std::fabs(im.value(0, y) - im.value(n - 1, y)));
    }
    for (int x = 0; x < n; ++x) {
        for (int y = 0; y + 1 < n; ++y)
            inner = std::max(inner, std::fabs(im.value(x, y + 1) - im.value(x, y)));
        seam = std::max(seam, std::fabs(im.value(x, 0) - im.value(x, n - 1)));
    }
    return seam <= 3.0f * inner + 0.02f;
}

bool sameBits(const Image& a, const Image& b)
{
    return a.size == b.size && a.channels == b.channels && a.px.size() == b.px.size() &&
           std::memcmp(a.px.data(), b.px.data(), a.px.size() * sizeof(float)) == 0;
}

int cmdSelftest()
{
    Checks c;
    std::string err;
    Image img;

    // A uniform colour is exactly its parameter, every pixel.
    if (!evalPort(graphText(R"([{"id": "u", "type": "uniform", "params": {"color": [0.25, 0.5, 0.75, 0.5]}}])"), "u",
                  "color", 16, true, img, err)) {
        c.check("uniform colour", false, err);
    } else {
        bool exact = true;
        for (size_t i = 0; i < img.px.size(); i += 4)
            exact = exact && img.px[i] == 0.25f && img.px[i + 1] == 0.5f && img.px[i + 2] == 0.75f && img.px[i + 3] == 0.5f;
        c.check("uniform colour is exact", exact);
    }

    // A circle: 1 at its centre, 0 in the corner (the torus distance: the far corner is about 0.7 away).
    if (evalPort(graphText(R"([{"id": "c", "type": "circle", "params": {"radius": 0.25, "softness": 0}}])"), "c",
                 "value", 64, true, img, err))
        c.check("circle inside and outside", img.value(32, 32) == 1.0f && img.value(0, 0) == 0.0f);
    else
        c.check("circle inside and outside", false, err);

    // A mix at factor 0.25 of white and black is 0.75.
    if (evalPort(graphText(R"([{"id": "a", "type": "uniform", "params": {"color": [1, 1, 1, 1]}},
                              {"id": "b", "type": "uniform", "params": {"color": [0, 0, 0, 1]}},
                              {"id": "m", "type": "mix", "params": {"factor": 0.25}}])",
                           R"([{"from": "a", "out": "color", "to": "m", "in": "a"},
                              {"from": "b", "out": "color", "to": "m", "in": "b"}])"),
                 "m", "out", 8, true, img, err))
        c.check("mix lerps", img.channels == 4 && img.px[0] == 0.75f && img.px[3] == 1.0f);
    else
        c.check("mix lerps", false, err);

    // Tiling: the wrap of each continuous generator is no larger a step than its interior.
    struct Tile {
        const char* name;
        const char* node;
    };
    const Tile tiles[] = {
        {"perlin", R"([{"id": "g", "type": "perlin", "params": {"cells": 4}}])"},
        {"fbm", R"([{"id": "g", "type": "fbm", "params": {"cells": 3, "octaves": 4}}])"},
        {"gradient", R"([{"id": "g", "type": "gradient", "params": {"angle": 30, "repeats": 2}}])"},
        {"sine gradient", R"([{"id": "g", "type": "gradient", "params": {"angle": 0, "repeats": 2, "wave": "sine"}}])"},
        {"radial", R"([{"id": "g", "type": "radial", "params": {"radius": 0.4}}])"},
        {"soft circle", R"([{"id": "g", "type": "circle", "params": {"radius": 0.3, "softness": 0.1}}])"},
        {"soft polygon", R"([{"id": "g", "type": "polygon", "params": {"radius": 0.3, "sides": 5, "softness": 0.05}}])"},
        {"voronoi", R"([{"id": "g", "type": "voronoi", "params": {"cells": 5, "mode": "f1"}}])"},
        {"soft checker", R"([{"id": "g", "type": "checker", "params": {"columns": 3, "rows": 4, "softness": 0.2}}])"},
    };
    for (const Tile& t : tiles) {
        const std::string name = std::string("tiles: ") + t.name;
        if (!evalPort(graphText(t.node), "g", "value", 64, true, img, err)) {
            c.check(name.c_str(), false, err);
            continue;
        }
        c.check(name.c_str(), seamless(img));
    }

    // The same bits on one thread and on the job system, and on a second run.
    const std::string detText = graphText(
        R"([{"id": "p", "type": "perlin", "params": {"cells": 6}},
            {"id": "f", "type": "fbm", "params": {"cells": 4, "octaves": 5}},
            {"id": "v", "type": "voronoi", "params": {"cells": 6, "mode": "edges"}},
            {"id": "b", "type": "bricks", "params": {}},
            {"id": "bl", "type": "blur", "params": {"radius": 6}},
            {"id": "w", "type": "warp", "params": {"strength": 0.1}},
            {"id": "h", "type": "normal_from_height", "params": {}}])",
        R"([{"from": "f", "out": "value", "to": "w", "in": "in"},
            {"from": "p", "out": "value", "to": "w", "in": "map"},
            {"from": "w", "out": "out", "to": "bl", "in": "in"},
            {"from": "bl", "out": "out", "to": "h", "in": "height"}])");
    const struct {
        const char* node;
        const char* port;
    } detNodes[] = {{"p", "value"}, {"f", "value"}, {"v", "value"}, {"b", "value"},
                    {"bl", "out"}, {"w", "out"},    {"h", "normal"}};
    for (const auto& d : detNodes) {
        Image serial, parallel, again;
        const bool ok = evalPort(detText, d.node, d.port, 96, true, serial, err) &&
                        evalPort(detText, d.node, d.port, 96, false, parallel, err) &&
                        evalPort(detText, d.node, d.port, 96, false, again, err);
        c.check((std::string("same bits, one thread and the jobs: ") + d.node).c_str(),
                ok && sameBits(serial, parallel) && sameBits(parallel, again), err);
    }

    // Errors: a cycle names both nodes; an unknown type and a bad parameter name their node; the
    // graph compiles without throwing.
    const MaterialGraphResult cyc = compileMaterialGraph(graphText(
        R"([{"id": "a", "type": "invert"}, {"id": "b", "type": "invert"}])",
        R"([{"from": "a", "out": "out", "to": "b", "in": "in"}, {"from": "b", "out": "out", "to": "a", "in": "in"}])"));
    bool namesA = false, namesB = false;
    for (const MaterialGraphError& e : cyc.errors) {
        namesA = namesA || (e.node == "a" && e.text.find("cycle") != std::string::npos);
        namesB = namesB || (e.node == "b" && e.text.find("cycle") != std::string::npos);
    }
    c.check("a cycle names its nodes", namesA && namesB && !cyc.ok());

    const MaterialGraphResult unknown =
        compileMaterialGraph(graphText(R"([{"id": "p1", "type": "perln"}])"));
    c.check("an unknown type names its node",
            unknown.errors.size() == 1 && unknown.errors[0].node == "p1" && !unknown.ok());

    const MaterialGraphResult badParam = compileMaterialGraph(
        graphText(R"([{"id": "p1", "type": "perlin", "params": {"cells": 0, "octave": 3}}])"));
    c.check("a bad parameter names its node", badParam.errors.size() == 2 && badParam.errors[0].node == "p1");

    const MaterialGraphResult broken = compileMaterialGraph("{ not json");
    c.check("broken JSON is an error, not a throw", !broken.ok() && broken.errors.size() == 1);

    std::printf("%s\n", c.failed ? "matgraph selftest: FAILED" : "matgraph selftest: all ok");
    return c.failed ? 1 : 0;
}

}  // namespace

int matgraphMain(int argc, char** argv)
{
    dmath::setupFloatingPoint();
    if (argc < 3) {
        std::fputs(kUsage, stderr);
        return 2;
    }
    const std::string cmd = argv[2];
    Args args;
    std::string error;
    if (!parseArgs(argc, argv, args, error)) {
        std::fprintf(stderr, "falcon matgraph: %s\n%s", error.c_str(), kUsage);
        return 2;
    }
    int rc = 2;
    if (cmd == "render")
        rc = cmdRender(args);
    else if (cmd == "export")
        rc = cmdExport(args);
    else if (cmd == "info")
        rc = cmdInfo(args);
    else if (cmd == "nodes")
        rc = cmdNodes(args);
    else if (cmd == "selftest")
        rc = cmdSelftest();
    else
        std::fputs(kUsage, stderr);
    jobs::shutdown();
    return rc;
}

}  // namespace fx::matgraph
