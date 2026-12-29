#pragma once

// What the engine asks of the operating system outside the files that belong to one OS
// (process_*.cpp, dir_watch_*.cpp, system_stats_*.cpp, freeze_watch_*.cpp):
// platform_win32.cpp on Windows, platform_posix.cpp on Linux and macOS, platform_web.cpp in a browser.

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace fx::platform {

// This executable, and the folder it is in.
std::filesystem::path executablePath();
std::filesystem::path executableDir();

// A shared library by full path, its own dependencies found beside it; null when it didn't load
// (lastError() says why).
void* loadLibrary(const std::filesystem::path& path);
void* librarySymbol(void* library, const char* name);
void freeLibrary(void* library);
// The last loadLibrary failure, as text.
std::string lastError();

// A shared library's file name here: "phonon" -> phonon.dll, libphonon.so, libphonon.dylib.
std::string libraryFileName(std::string_view stem);

// Names the calling thread for debuggers and profilers.
void setThreadName(std::string_view name);

// The calling thread yields to the others when the cores are busy: background work (an endless
// terrain's tile loaders) that would otherwise take the main thread's core for milliseconds.
void lowerThreadPriority();
// The calling thread before the others of the program when there are more of them than cores (Windows; not
// allowed to an ordinary program elsewhere).
void raiseThreadPriority();

uint32_t processId();

struct ProcessMemory {
    uint64_t residentBytes = 0;  // in RAM now (working set)
    uint64_t privateBytes = 0;   // committed and not shared
};
ProcessMemory processMemory();

// In a browser: gives the main thread back to it until it is time for the next frame (elsewhere nothing). Main thread.
void waitForDisplayFrame();

// Milliseconds since this process started.
double msSinceProcessStart();

// The user's Documents folder (empty if unknown).
std::filesystem::path documentsDir();
// Where Falcon keeps what it can make again, per user and machine (empty if unknown):
// %LOCALAPPDATA%/Falcon, ~/Library/Caches/Falcon, $XDG_CACHE_HOME/falcon or ~/.cache/falcon
// ($FALCON_CACHE_DIR instead when set: tests).
std::filesystem::path localCacheDir();

// Into the Recycle Bin / Trash, undoable from there. False: nothing or not everything moved.
bool moveToTrash(const std::vector<std::filesystem::path>& paths);
// Opens the file browser at `path`'s folder with it selected.
void revealInFileBrowser(const std::filesystem::path& path);

// A path as UTF-8 with this OS's separators (path::string() is the ANSI code page on Windows).
inline std::string utf8(const std::filesystem::path& path)
{
    const std::u8string s = path.u8string();
    return std::string(s.begin(), s.end());
}

// fopen with a path that may hold any characters ("wx": create only, fail if it exists).
FILE* openFile(const std::filesystem::path& path, const char* mode);

// What executables and shared libraries end in here: ".exe" / "" and ".dll" / ".so" / ".dylib"
// (NativeAOT names a library Game.so, without libraryFileName's "lib").
constexpr const char* executableSuffix()
{
#if defined(_WIN32)
    return ".exe";
#else
    return "";
#endif
}
constexpr const char* sharedLibrarySuffix()
{
#if defined(_WIN32)
    return ".dll";
#elif defined(__APPLE__)
    return ".dylib";
#else
    return ".so";
#endif
}

// .NET's runtime identifier for this OS and CPU (dotnet publish -r).
constexpr const char* dotnetRid()
{
#if defined(_WIN32)
    return "win-x64";
#elif defined(__APPLE__)
    return "osx-arm64";
#elif defined(__aarch64__)
    return "linux-arm64";
#else
    return "linux-x64";
#endif
}

// First thing in main: where the program's output goes. falcon.exe on Windows is a windowed
// program (no console window of its own when started from Explorer): started from a terminal it
// writes to that terminal; output handed to it (a pipe or file: tests, a cook's error file) is used
// as it is. `ownConsole` (a dedicated server, which reads commands typed on its input): a console
// window of its own when its input isn't handed to it. Nothing to do elsewhere.
void setupStdio(bool ownConsole);
// A line (with its line end) to the error output, console or not, and the debugger's output:
// the log's on Windows (main.cpp). SDL's own log output writes only when the parent process has
// a console, so a child of a windowed parent (the editor's cook, its previews) would lose its log.
void writeErrorLine(std::string_view utf8);

// Flat rectangles painted into a native window (an HWND) straight away, without the GPU: what a
// window shows from the moment it appears until its first frame (the launcher's page, as it will
// look, while the GPU driver starts). Window pixels; colour 0xRRGGBB. Nothing to do elsewhere.
struct PaintRect {
    int x, y, w, h;
    uint32_t rgb;
};
void paintWindow(void* nativeWindow, const PaintRect* rects, size_t count);
// An image painted the same way at the window's top left: width x height pixels, 4 bytes each
// (B, G, R, unused), rows top to bottom.
void paintWindowImage(void* nativeWindow, int width, int height, const void* bgra);

// Sets an environment variable for this process and the ones it starts.
void setEnv(const char* name, const std::string& value);
// Whether it is set to something.
bool hasEnv(const char* name);

}  // namespace fx::platform
