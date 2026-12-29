// What belongs to one OS (app/process.h, core/dir_watch.h, core/system_stats.h, core/freeze_watch.h), in a browser:
// no other programs, no files that change, the memory the module has, and the browser's own report of a frozen page.

#include "app/process.h"
#include "core/dir_watch.h"
#include "core/freeze_watch.h"
#include "core/platform.h"
#include "core/system_stats.h"

#include <emscripten/heap.h>

namespace fx {

std::string falconExe() { return platform::utf8(platform::executablePath()); }
int runFalcon(const std::vector<std::string>&) { return -1; }
bool startFalcon(const std::vector<std::string>&) { return false; }
bool openConsole(const std::vector<std::string>&) { return false; }
void* startFalconTracked(const std::vector<std::string>&, const std::string&) { return nullptr; }
void* startProgramTracked(const std::string&, const std::vector<std::string>&, const std::string&) { return nullptr; }
bool falconFinished(void*, int& code)
{
    code = -1;
    return true;
}
void stopFalcon(void*) {}
bool processShowsWindow(void*) { return false; }
void releaseFalcon(void*) {}
uint32_t currentProcessId() { return platform::processId(); }
bool processRunning(uint32_t) { return false; }

struct DirectoryWatch::Impl {};
DirectoryWatch::DirectoryWatch() = default;
DirectoryWatch::~DirectoryWatch() = default;
void DirectoryWatch::watch(const std::string& directory) { directory_ = directory; }
bool DirectoryWatch::active() const { return false; }
bool DirectoryWatch::poll(std::vector<std::string>&, uint32_t) { return false; }

namespace systemstats {
SystemUsage latest()
{
    SystemUsage u;
    u.ramProcessMB = u.ramCommittedMB = float(double(emscripten_get_heap_size()) / (1024.0 * 1024.0));
    u.ramTotalMB = float(double(emscripten_get_heap_max()) / (1024.0 * 1024.0));
    return u;
}
void shutdown() {}
}  // namespace systemstats

namespace freezewatch {
void keepLog() {}
void start(float, const std::string&) {}
void stop() {}
void heartbeat(uint64_t) {}
std::string lastReport() { return {}; }
void testFreeze(uint32_t) {}
}  // namespace freezewatch

}  // namespace fx
