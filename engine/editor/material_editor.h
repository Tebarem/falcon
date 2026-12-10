#pragma once

// The editor's Material tab <-> a project's procedural material graphs (.fmatgraph,
// assets/material_graph.h): the node graph, its previews and its export. The page (ui/editor/
// materialgraph.js) edits the graph's JSON; the engine compiles it (errors per node, at once) and
// evaluates it on a worker thread (the previews and the node thumbnails, dropped when a newer edit
// has been asked for). Images travel as PNG data URLs.
//   page -> engine  editor.matgraph.open {path}            the graph opens in the tab: show, then graph
//                   editor.matgraph.compile {path, text, seq, size?}
//                                                          the page's edit: compiled (errors at once,
//                                                          answered with graph); evaluated at size (the
//                                                          previews' side, 32..512, default 256): previews
//                   editor.matgraph.thumbnails {path, text, seq, nodes?: [ids]}
//                                                          the node thumbnails (the first output of each
//                                                          node, 96 px; nodes unset: every node with an
//                                                          output); answered with thumbs
//                   editor.matgraph.save {path, text}      written (inside the project only); saved
//                   editor.matgraph.create {folder}        a new graph "New Material Graph" (unique name)
//                                                          in the project folder: show, then graph
//                   editor.matgraph.export {path, text?, size?, folder?}
//                                                          the maps and the .fmat written next to the graph,
//                                                          or into `folder` (project-relative); `text`
//                                                          (the page's, unsaved edits too) when given, else
//                                                          the file; size 8..4096 (default: the graph's);
//                                                          answered with exported; the asset list rescans
//                   editor.matgraph.close                  the tab closed: nothing is pending
//                   editor.matgraph.do {op, ...}           (scripts) an edit of the canvas, by name: the page
//                                                          runs it (materialgraph.js run())
//   engine -> page  editor.matgraph.show {path}            open the Material tab on this graph
//                   editor.matgraph.graph {path, seq, text?, name, size, errors: [{node, text}],
//                   library?: [...]}                       after open (with "text", the file's; seq 0), compile
//                                                          (seq: the request's); "library" on the first graph of
//                                                          an engine run only: the node library (see below).
//                                                          Previews and thumbs of an opened graph carry seq 0,
//                                                          which the page takes whatever it asked for last
//                   editor.matgraph.previews {path, seq, size, maps: {slot: dataUrl ("" when not connected)},
//                                             connected: {slot: bool}, error}
//                                                          the output node's maps, slots baseColor, normal,
//                                                          metallic, roughness, occlusion, height, emissive
//                                                          (the .fmat's factor when not connected: no picture)
//                   editor.matgraph.thumbs {path, seq, thumbs: {node id: dataUrl}, errors: {node id: text}}
//   engine -> page  editor.matgraph.saved {path, error}    error "" when written
//                   editor.matgraph.exported {path, folder, files: [project paths], error}
//
// The library: [{type, category, label, summary, inputs: [{name, channels, required}],
// outputs: [{name, channels}], params: [{name, type, default, min, max, choices}]}] in the order
// the editor lists them. channels: 1 a value, 4 a colour, 0 as its input (an output) or either (an
// input). type: number, int, bool, choice, color, stops. default: a number, a bool, a choice's
// name, [r, g, b, a], or the stops as [[pos, r, g, b, a], ...]; min and max for number and int;
// choices for a choice. Thumbnails and previews are PNG data URLs; `seq` (the page's counter)
// lets the page drop a stale answer.

#include "assets/material_graph.h"
#include "core/json.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fx {

class UiLayer;

class MaterialEditor {
public:
    ~MaterialEditor();
    void init(std::string projectDir);
    // An editor.matgraph.* message from the page; false if it was not one.
    bool handle(const std::string& type, const Json& m, UiLayer& ui);
    // The finished evaluations are sent to the page (main thread, once a frame).
    void update(UiLayer& ui);
    bool open() const { return !path_.empty(); }
    const std::string& graph() const { return path_; }
    bool takeCreated() { return std::exchange(created_, false); }  // a graph or an export was written: the asset list rescans

private:
    struct Job {
        enum class Kind : uint8_t { Compile, Thumbs, Export } kind = Kind::Compile;
        uint64_t seq = 0;                  // the page's request (0: opened, or an export: never dropped)
        std::string path;                  // (a project path, for the answer)
        std::shared_ptr<const matgraph::MaterialGraphResult> graph;
        std::vector<std::string> nodes;    // Thumbs
        int size = 256;                    // Compile, Thumbs: the picture's side; Export: 0 the graph's
        std::string folder, root, outDir, baseName;  // Export: the folder as the page named it, the project, the absolute folder, the file's stem
    };
    struct Done {
        Job::Kind kind = Job::Kind::Compile;
        uint64_t seq = 0;
        std::string path, folder, error;
        int size = 0;
        std::vector<std::pair<std::string, std::string>> images;  // (slot or node id, data URL)
        std::vector<std::pair<std::string, std::string>> errors;  // (node id, text)
        std::vector<std::string> files;                           // Export: the project paths written
        std::vector<std::pair<std::string, bool>> connected;      // Compile: per map slot, in order
    };

    void openGraph(UiLayer& ui, const std::string& path);
    void sendGraph(UiLayer& ui, const std::string& path, const matgraph::MaterialGraphResult& graph, const std::string* text, uint64_t seq);
    void enqueue(Job job);
    void work();
    Done run(const Job& job);
    void send(UiLayer& ui, const Done& d);

    std::string projectDir_;
    std::string path_;      // the open graph ("" none)
    bool libraryShown_ = false;
    bool created_ = false;
    uint64_t seq_ = 0;      // the newest compile or thumbs request's seq (older answers are dropped)

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Job> jobs_;  // (under mutex_)
    std::vector<Done> done_;  // (under mutex_)
    bool stop_ = false;      // (under mutex_)
    std::thread worker_;
};

}  // namespace fx
