#include "editor/material_editor.h"

#include "ui/ui_layer.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fx {

namespace {

// A project path's file ("" when outside the project, or no project): the rule the Animator uses.
std::filesystem::path projectPath(const std::string& dir, const std::string& path)
{
    if (dir.empty() || path.empty() || path.find("..") != std::string::npos || std::filesystem::path(path).is_absolute())
        return {};
    return std::filesystem::path(dir) / path;
}

// A project file's text; false when it can't be read.
bool readText(const std::string& dir, const std::string& path, std::string& text)
{
    const std::filesystem::path file = projectPath(dir, path);
    std::ifstream in(file, std::ios::binary);
    if (file.empty() || !in)
        return false;
    std::stringstream s;
    s << in.rdbuf();
    text = s.str();
    return true;
}

std::string base64(const std::string& bytes)
{
    static const char* const kTable = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const uint32_t b0 = uint8_t(bytes[i]);
        const uint32_t b1 = i + 1 < bytes.size() ? uint8_t(bytes[i + 1]) : 0u;
        const uint32_t b2 = i + 2 < bytes.size() ? uint8_t(bytes[i + 2]) : 0u;
        const uint32_t n = b0 << 16 | b1 << 8 | b2;
        out += kTable[n >> 18 & 63];
        out += kTable[n >> 12 & 63];
        out += i + 1 < bytes.size() ? kTable[n >> 6 & 63] : '=';
        out += i + 2 < bytes.size() ? kTable[n & 63] : '=';
    }
    return out;
}

// A picture as a PNG data URL ("" with `error` when it can't be written). The PNG goes through a
// temporary file: the matgraph writer makes files.
std::string pngUrl(const matgraph::Image& image, matgraph::MapEncoding encoding, std::string& error)
{
    static std::atomic<uint32_t> files{0};
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (ec) {
        error = ec.message();
        return {};
    }
    const std::filesystem::path file = dir / ("falcon-matgraph-" + std::to_string(files++) + ".png");
    if (!matgraph::writeImagePng(image, encoding, file.string(), error))
        return {};
    std::ifstream in(file, std::ios::binary);
    std::stringstream bytes;
    bytes << in.rdbuf();
    in.close();
    std::filesystem::remove(file, ec);
    return "data:image/png;base64," + base64(bytes.str());
}

// The output ids of the nodes that have an output (the thumbnails' nodes).
std::vector<std::string> outputNodes(const matgraph::MaterialGraphResult& graph)
{
    std::vector<std::string> ids;
    for (const matgraph::MaterialGraphNode& n : graph.doc.nodes)
        if (const matgraph::NodeSpec* spec = matgraph::findNodeSpec(n.type); spec && !spec->outputs.empty())
            ids.push_back(n.id);
    return ids;
}

// The node library as the page lists it (see material_editor.h).
void writeLibrary(JsonWriter& w)
{
    w.beginArray("library");
    for (const matgraph::NodeSpec& n : matgraph::nodeLibrary()) {
        w.beginObject().value("type", n.type).value("category", n.category).value("label", n.label).value("summary", n.summary);
        w.beginArray("inputs");
        for (const matgraph::PortSpec& p : n.inputs)
            w.beginObject().value("name", p.name).value("channels", uint32_t(p.channels)).value("required", p.required).endObject();
        w.endArray();
        w.beginArray("outputs");
        for (const matgraph::PortSpec& p : n.outputs)
            w.beginObject().value("name", p.name).value("channels", uint32_t(p.channels)).endObject();
        w.endArray();
        w.beginArray("params");
        for (const matgraph::ParamSpec& p : n.params) {
            w.beginObject().value("name", p.name);
            switch (p.type) {
            case matgraph::ParamType::Number:
            case matgraph::ParamType::Int:
                w.value("type", p.type == matgraph::ParamType::Int ? "int" : "number").value("default", double(p.def[0]))
                    .value("min", double(p.min)).value("max", double(p.max));
                break;
            case matgraph::ParamType::Bool:
                w.value("type", "bool").value("default", p.def[0] != 0.0f);
                break;
            case matgraph::ParamType::Choice: {
                std::vector<std::string> names;
                const std::string list = p.choices ? p.choices : "";
                for (size_t at = 0;;) {
                    const size_t bar = list.find('|', at);
                    names.push_back(list.substr(at, bar == std::string::npos ? std::string::npos : bar - at));
                    if (bar == std::string::npos)
                        break;
                    at = bar + 1;
                }
                const size_t index = std::min(size_t(std::max(p.def[0], 0.0f)), names.size() - 1);
                w.value("type", "choice").value("default", names[index].c_str()).beginArray("choices");
                for (const std::string& name : names)
                    w.value(nullptr, std::string_view(name));
                w.endArray();
                break;
            }
            case matgraph::ParamType::Color:
                w.value("type", "color").beginArray("default");
                for (float c : p.def)
                    w.value(nullptr, double(c));
                w.endArray();
                break;
            case matgraph::ParamType::Stops:
                w.value("type", "stops").beginArray("default").endArray();
                break;
            }
            w.endObject();
        }
        w.endArray().endObject();
    }
    w.endArray();
}

// A new graph: a Perlin noise, a colour ramp, the output's base colour.
constexpr const char* kStarterGraph = R"({"format": 1, "name": "New Material Graph", "size": 1024, "seed": 0,
  "nodes": [{"id": "noise", "type": "perlin", "at": [40, 40], "params": {"cells": 4}},
            {"id": "colour", "type": "ramp", "at": [280, 40],
             "params": {"stops": [[0, 0.05, 0.05, 0.05], [1, 0.8, 0.75, 0.6]]}},
            {"id": "out", "type": "output", "at": [520, 40]}],
  "links": [{"from": "noise", "out": "value", "to": "colour", "in": "in"},
            {"from": "colour", "out": "color", "to": "out", "in": "baseColor"}],
  "material": {"metallic": 0, "roughness": 0.8}}
)";

}  // namespace

MaterialEditor::~MaterialEditor()
{
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    if (worker_.joinable())
        worker_.join();
}

void MaterialEditor::init(std::string projectDir)
{
    projectDir_ = std::move(projectDir);
    path_.clear();
}

bool MaterialEditor::handle(const std::string& type, const Json& m, UiLayer& ui)
{
    if (!type.starts_with("editor.matgraph."))
        return false;
    if (type == "editor.matgraph.do") {  // (scripts) an edit of the canvas, by name: the page runs it
        ui.send(m.dump(0));
    } else if (type == "editor.matgraph.open") {
        openGraph(ui, m.getString("path"));
    } else if (type == "editor.matgraph.compile") {
        // The graph's errors at once; its previews on the worker (dropped if an edit comes first).
        const std::string path = m.getString("path");
        const uint64_t seq = uint64_t(m.getNumber("seq", 0.0));
        const auto graph = std::make_shared<const matgraph::MaterialGraphResult>(matgraph::compileMaterialGraph(m.getString("text")));
        seq_ = std::max(seq_, seq);
        sendGraph(ui, path, *graph, nullptr, seq);
        Job job;
        job.kind = Job::Kind::Compile;
        job.seq = seq;
        job.path = path;
        job.graph = graph;
        job.size = std::clamp(int(m.getNumber("size", 256.0)), 32, 512);
        enqueue(std::move(job));
    } else if (type == "editor.matgraph.thumbnails") {
        const std::string path = m.getString("path");
        const uint64_t seq = uint64_t(m.getNumber("seq", 0.0));
        const auto graph = std::make_shared<const matgraph::MaterialGraphResult>(matgraph::compileMaterialGraph(m.getString("text")));
        seq_ = std::max(seq_, seq);
        Job job;
        job.kind = Job::Kind::Thumbs;
        job.seq = seq;
        job.path = path;
        job.graph = graph;
        job.size = 96;
        if (const Json* list = m.get("nodes"); list && list->type == Json::Type::Array) {
            for (const Json& id : list->array)
                job.nodes.push_back(id.str);
        } else {
            job.nodes = outputNodes(*graph);
        }
        if (graph->ok()) {
            enqueue(std::move(job));
        } else {  // (no picture of a broken graph: the errors say why)
            Done d;
            d.kind = Job::Kind::Thumbs;
            d.seq = seq;
            d.path = path;
            send(ui, d);
        }
    } else if (type == "editor.matgraph.save") {
        const std::string path = m.getString("path");
        const std::string text = m.getString("text");
        std::string error;
        // (checked before the file is opened: opening it truncates it)
        const std::filesystem::path file = path.ends_with(".fmatgraph") ? projectPath(projectDir_, path) : std::filesystem::path();
        if (!path.ends_with(".fmatgraph")) {
            error = "Not a material graph: " + path;
        } else if (file.empty()) {
            error = "Can't write " + path;
        } else {
            std::ofstream out(file, std::ios::binary);
            if (!out)
                error = "Can't write " + path;
            else
                out.write(text.data(), std::streamsize(text.size()));
        }
        JsonWriter w;
        w.beginObject().value("type", "editor.matgraph.saved").value("path", path).value("error", error).endObject();
        ui.send(w.str());
    } else if (type == "editor.matgraph.create") {
        // A new graph in the folder ("New Material Graph", numbered when taken), and it opens.
        const std::string folder = m.getString("folder", "Assets");
        std::string path;
        for (int n = 0; n < 1000 && path.empty(); ++n) {
            const std::string candidate = folder + "/New Material Graph" + (n ? " " + std::to_string(n) : std::string()) + ".fmatgraph";
            std::error_code ec;
            const std::filesystem::path f = projectPath(projectDir_, candidate);
            if (!f.empty() && !std::filesystem::exists(f, ec))
                path = candidate;
        }
        const std::filesystem::path file = projectPath(projectDir_, path);
        std::error_code ec;
        std::filesystem::create_directories(file.parent_path(), ec);
        std::ofstream out(file, std::ios::binary);
        if (path.empty() || !out)
            return true;
        out << kStarterGraph;
        out.close();
        created_ = true;
        openGraph(ui, path);
    } else if (type == "editor.matgraph.export") {
        // The maps and the .fmat: next to the graph, or into a project folder. The text (the page's,
        // unsaved edits too) when given, else the file.
        const std::string path = m.getString("path");
        Done d;
        d.kind = Job::Kind::Export;
        d.path = path;
        std::string text;
        const Json* given = m.get("text");
        if (given && given->type == Json::Type::String)
            text = given->str;
        else if (!readText(projectDir_, path, text))
            d.error = "Can't read " + path;
        const auto graph = std::make_shared<const matgraph::MaterialGraphResult>(matgraph::compileMaterialGraph(text));
        if (d.error.empty() && !graph->ok())
            d.error = "The graph has " + std::to_string(graph->errors.size()) + " error(s): " + graph->errors.front().text;
        // (the folder: the project's, "" the project's root; the graph's own folder when not given)
        std::string folder = m.getString("folder");
        if (!m.get("folder"))
            folder = std::filesystem::path(path).parent_path().generic_string();
        d.folder = folder;
        std::filesystem::path outDir;
        if (projectDir_.empty())
            d.error = d.error.empty() ? "No project to export into" : d.error;
        else
            outDir = folder.empty() ? std::filesystem::path(projectDir_) : projectPath(projectDir_, folder);
        if (d.error.empty() && outDir.empty())
            d.error = "Can't export into " + folder;
        if (!d.error.empty()) {
            send(ui, d);
            return true;
        }
        const int size = int(m.getNumber("size", 0.0));  // (0: the graph's own)
        Job job;
        job.kind = Job::Kind::Export;
        job.path = path;
        job.folder = folder;
        job.root = projectDir_;
        job.outDir = outDir.string();
        job.baseName = std::filesystem::path(path).stem().string();
        job.graph = graph;
        job.size = size == 0 ? 0 : std::clamp(size, 8, 4096);
        enqueue(std::move(job));
    } else if (type == "editor.matgraph.close") {
        path_.clear();
    }
    return true;
}

void MaterialEditor::openGraph(UiLayer& ui, const std::string& path)
{
    path_ = path;
    JsonWriter show;
    show.beginObject().value("type", "editor.matgraph.show").value("path", path).endObject();
    ui.send(show.str());
    std::string text;
    if (!readText(projectDir_, path, text)) {
        matgraph::MaterialGraphResult missing;
        missing.errors.push_back({"", "Can't read " + path});
        sendGraph(ui, path, missing, nullptr, 0);
        return;
    }
    const auto graph = std::make_shared<const matgraph::MaterialGraphResult>(matgraph::compileMaterialGraph(text));
    sendGraph(ui, path, *graph, &text, 0);
    if (!graph->ok())
        return;
    Job previews;  // (seq 0: the graph as opened, taken whatever the page asked for last)
    previews.kind = Job::Kind::Compile;
    previews.path = path;
    previews.graph = graph;
    previews.size = 256;
    Job thumbs = previews;
    thumbs.kind = Job::Kind::Thumbs;
    thumbs.size = 96;
    thumbs.nodes = outputNodes(*graph);
    enqueue(std::move(previews));
    enqueue(std::move(thumbs));
}

void MaterialEditor::sendGraph(UiLayer& ui, const std::string& path, const matgraph::MaterialGraphResult& graph, const std::string* text, uint64_t seq)
{
    JsonWriter w;
    w.beginObject().value("type", "editor.matgraph.graph").value("path", path).value("seq", seq);
    if (text)
        w.value("text", *text);
    w.value("name", graph.doc.name).value("size", graph.doc.size);
    w.beginArray("errors");
    for (const matgraph::MaterialGraphError& e : graph.errors)
        w.beginObject().value("node", e.node).value("text", e.text).endObject();
    w.endArray();
    if (!libraryShown_) {  // (the page keeps it)
        libraryShown_ = true;
        writeLibrary(w);
    }
    w.endObject();
    ui.send(w.str());
}

void MaterialEditor::enqueue(Job job)
{
    std::lock_guard lock(mutex_);
    if (job.seq)  // an older edit's pictures are no use now
        std::erase_if(jobs_, [&](const Job& j) { return j.seq && j.seq < job.seq; });
    jobs_.push_back(std::move(job));
    if (!worker_.joinable())
        worker_ = std::thread([this] { work(); });
    wake_.notify_one();
}

void MaterialEditor::work()
{
    for (;;) {
        Job job;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return stop_ || !jobs_.empty(); });
            if (stop_)
                return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        Done d = run(job);
        std::lock_guard lock(mutex_);
        done_.push_back(std::move(d));
    }
}

MaterialEditor::Done MaterialEditor::run(const Job& job)
{
    // Serial: the worker never shares the job system with the frame. The bits are the same either way.
    matgraph::EvalSettings settings;
    settings.size = job.size;
    settings.serial = true;
    Done d;
    d.kind = job.kind;
    d.seq = job.seq;
    d.path = job.path;
    d.folder = job.folder;
    d.size = job.size;
    switch (job.kind) {
    case Job::Kind::Compile: {
        matgraph::MaterialMaps maps;
        if (!matgraph::evaluateMaterialGraph(*job.graph, settings, maps, d.error))
            d.error = d.error.empty() ? "The graph can't be evaluated" : d.error;
        for (uint32_t s = 0; s < uint32_t(matgraph::MapSlot::Count); ++s) {
            const matgraph::MapSlot slot = matgraph::MapSlot(s);
            const bool connected = maps.connected[s] && d.error.empty();
            d.connected.push_back({matgraph::mapSlotName(slot), connected});
            if (connected) {
                std::string error;
                if (std::string url = pngUrl(maps.maps[s], matgraph::mapEncoding(slot), error); !url.empty())
                    d.images.push_back({matgraph::mapSlotName(slot), std::move(url)});
                else
                    d.error = error;
            }
        }
        break;
    }
    case Job::Kind::Thumbs:
        for (const std::string& id : job.nodes) {
            const matgraph::MaterialGraphNode* node = nullptr;
            for (const matgraph::MaterialGraphNode& n : job.graph->doc.nodes)
                if (n.id == id)
                    node = &n;
            const matgraph::NodeSpec* spec = node ? matgraph::findNodeSpec(node->type) : nullptr;
            if (!spec || spec->outputs.empty())
                continue;
            matgraph::Image image;
            std::string error;
            if (!matgraph::evaluateNodeOutput(*job.graph, id, spec->outputs[0].name, settings, image, error)) {
                d.errors.push_back({id, error});
                continue;
            }
            const matgraph::MapEncoding encoding = image.channels == 4 ? matgraph::MapEncoding::Srgb : matgraph::MapEncoding::Linear;
            if (std::string url = pngUrl(image, encoding, error); !url.empty())
                d.images.push_back({id, std::move(url)});
            else
                d.errors.push_back({id, error});
        }
        break;
    case Job::Kind::Export: {
        std::vector<std::string> written;
        if (!matgraph::exportMaterialGraph(*job.graph, job.outDir, job.baseName, settings, &written, d.error))
            break;
        for (const std::string& f : written)
            d.files.push_back(std::filesystem::path(f).lexically_relative(job.root).generic_string());
        break;
    }
    }
    return d;
}

void MaterialEditor::update(UiLayer& ui)
{
    std::vector<Done> done;
    {
        std::lock_guard lock(mutex_);
        done.swap(done_);
    }
    for (const Done& d : done) {
        if (d.seq && d.seq < seq_)  // (a newer edit was asked for since)
            continue;
        if (d.kind == Job::Kind::Export && d.error.empty())
            created_ = true;  // (new files: the asset list rescans)
        send(ui, d);
    }
}

void MaterialEditor::send(UiLayer& ui, const Done& d)
{
    const auto find = [](const std::vector<std::pair<std::string, std::string>>& v, const std::string& key) {
        for (const auto& [k, value] : v)
            if (k == key)
                return value;
        return std::string();
    };
    JsonWriter w;
    switch (d.kind) {
    case Job::Kind::Compile:
        w.beginObject().value("type", "editor.matgraph.previews").value("path", d.path).value("seq", d.seq).value("size", d.size);
        w.beginObject("maps");
        for (const auto& entry : d.connected)
            w.value(entry.first.c_str(), find(d.images, entry.first));
        w.endObject();
        w.beginObject("connected");
        for (const auto& entry : d.connected)
            w.value(entry.first.c_str(), entry.second);
        w.endObject();
        w.value("error", d.error).endObject();
        break;
    case Job::Kind::Thumbs:
        w.beginObject().value("type", "editor.matgraph.thumbs").value("path", d.path).value("seq", d.seq);
        w.beginObject("thumbs");
        for (const auto& [id, url] : d.images)
            w.value(id.c_str(), url);
        w.endObject();
        w.beginObject("errors");
        for (const auto& [id, text] : d.errors)
            w.value(id.c_str(), text);
        w.endObject().endObject();
        break;
    case Job::Kind::Export:
        w.beginObject().value("type", "editor.matgraph.exported").value("path", d.path).value("folder", d.folder);
        w.beginArray("files");
        for (const std::string& f : d.files)
            w.value(nullptr, std::string_view(f));
        w.endArray().value("error", d.error).endObject();
        break;
    }
    ui.send(w.str());
}

}  // namespace fx
