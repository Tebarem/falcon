// core/platform.h in a browser (Emscripten): one program, no processes, files in memory.

#include "core/platform.h"

#include <emscripten.h>
#include <emscripten/heap.h>
#include <emscripten/html5.h>
#include <emscripten/threading.h>

#include <cstdlib>
#include <cstring>

// The game's scripts are linked into the program (runtime/web); without them this is null.
extern "C" __attribute__((weak)) int falcon_script_init(void* native, void* managed, const char* gamePath);

// The browser's next frame; a hidden page gets none, and goes on slowly. (Module.onFirstFrame: the page's, once a frame
// was drawn.)
EM_ASYNC_JS(void, falconDisplayFrame, (), {
    Module.frames = (Module.frames || 0) + 1;
    if (Module.frames === 2 && Module.onFirstFrame)
        Module.onFirstFrame();
    await new Promise((resolve) => {
        let done = false;
        const go = () => {
            if (!done) {
                done = true;
                resolve();
            }
        };
        requestAnimationFrame(go);
        setTimeout(go, 250);
    });
});

namespace fx::platform {

namespace fs = std::filesystem;

namespace {
thread_local std::string t_lastError;
const double g_start = emscripten_get_now();
char g_linkedScripts;  // loadLibrary's handle for what is linked in
}  // namespace

fs::path executablePath() { return "/falcon"; }
fs::path executableDir() { return "/"; }

void* loadLibrary(const fs::path& path)
{
    const std::string stem = path.stem().string();
    if (stem == "Game" && &falcon_script_init)
        return &g_linkedScripts;
    t_lastError = "a browser loads no libraries (the game's scripts are linked into the page)";
    return nullptr;
}

void* librarySymbol(void* library, const char* name)
{
    if (library == &g_linkedScripts && std::strcmp(name, "falcon_script_init") == 0)
        return reinterpret_cast<void*>(&falcon_script_init);
    return nullptr;
}

void freeLibrary(void*) {}
std::string lastError() { return t_lastError; }
std::string libraryFileName(std::string_view stem) { return "lib" + std::string(stem) + ".so"; }

void setThreadName(std::string_view name) { emscripten_set_thread_name(pthread_self(), std::string(name).c_str()); }
void lowerThreadPriority() {}
void raiseThreadPriority() {}

uint32_t processId() { return 1; }

ProcessMemory processMemory()
{
    ProcessMemory m;
    m.residentBytes = m.privateBytes = emscripten_get_heap_size();
    return m;
}

void waitForDisplayFrame() { falconDisplayFrame(); }

double msSinceProcessStart() { return emscripten_get_now() - g_start; }

fs::path localCacheDir() { return {}; }
fs::path documentsDir() { return {}; }
bool moveToTrash(const std::vector<fs::path>&) { return false; }
void revealInFileBrowser(const fs::path&) {}

FILE* openFile(const fs::path& path, const char* mode) { return std::fopen(path.c_str(), mode); }

void setupStdio(bool) {}
void paintWindow(void*, const PaintRect*, size_t) {}
void paintWindowImage(void*, int, int, const void*) {}
void writeErrorLine(std::string_view utf8) { std::fwrite(utf8.data(), 1, utf8.size(), stderr); }
void setEnv(const char* name, const std::string& value) { ::setenv(name, value.c_str(), 1); }

bool hasEnv(const char* name)
{
    const char* value = std::getenv(name);
    return value && *value;
}

}  // namespace fx::platform
