#include "core/platform.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>

#include <cstdio>
#include <share.h>
namespace fx::platform {

namespace {

thread_local DWORD t_lastError = 0;

std::wstring wide(std::string_view utf8)
{
    if (utf8.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), int(utf8.size()), nullptr, 0);
    std::wstring out(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), int(utf8.size()), out.data(), n);
    return out;
}

ULONGLONG fileTimeTicks(const FILETIME& ft) { return (ULONGLONG(ft.dwHighDateTime) << 32) | ft.dwLowDateTime; }

bool usableHandle(DWORD which)
{
    const HANDLE h = GetStdHandle(which);
    return h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN;
}

// A console device as standard handle `which` and the C stream on it.
void reopenConsole(DWORD which, FILE* stream)
{
    const bool input = which == STD_INPUT_HANDLE;
    FILE* f = nullptr;
    if (freopen_s(&f, input ? "CONIN$" : "CONOUT$", input ? "r" : "w", stream) != 0)
        return;
    const HANDLE h = CreateFileW(input ? L"CONIN$" : L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE)
        SetStdHandle(which, h);
}

}  // namespace

void setupStdio(bool ownConsole)
{
    const bool in = usableHandle(STD_INPUT_HANDLE), out = usableHandle(STD_OUTPUT_HANDLE), err = usableHandle(STD_ERROR_HANDLE);
    if (ownConsole && !in) {
        // (the terminal's console would be shared with the shell, both reading what is typed)
        FreeConsole();
        if (AllocConsole()) {
            reopenConsole(STD_INPUT_HANDLE, stdin);
            reopenConsole(STD_OUTPUT_HANDLE, stdout);
            reopenConsole(STD_ERROR_HANDLE, stderr);
        }
    } else if ((!out || !err) && AttachConsole(ATTACH_PARENT_PROCESS)) {
        if (!out)
            reopenConsole(STD_OUTPUT_HANDLE, stdout);
        if (!err)
            reopenConsole(STD_ERROR_HANDLE, stderr);
    }
}

void paintWindow(void* nativeWindow, const PaintRect* rects, size_t count)
{
    const HWND window = static_cast<HWND>(nativeWindow);
    const HDC dc = window ? GetDC(window) : nullptr;
    if (!dc)
        return;
    for (size_t i = 0; i < count; ++i) {
        const PaintRect& r = rects[i];
        const HBRUSH brush = CreateSolidBrush(RGB((r.rgb >> 16) & 0xff, (r.rgb >> 8) & 0xff, r.rgb & 0xff));
        const RECT rc = {r.x, r.y, r.x + r.w, r.y + r.h};
        FillRect(dc, &rc, brush);
        DeleteObject(brush);
    }
    ReleaseDC(window, dc);
    GdiFlush();
}

void paintWindowImage(void* nativeWindow, int width, int height, const void* bgra)
{
    const HWND window = static_cast<HWND>(nativeWindow);
    const HDC dc = window ? GetDC(window) : nullptr;
    if (!dc)
        return;
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;  // (top-down)
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    SetDIBitsToDevice(dc, 0, 0, DWORD(width), DWORD(height), 0, 0, 0, UINT(height), bgra, &info, DIB_RGB_COLORS);
    ReleaseDC(window, dc);
    GdiFlush();
}

void writeErrorLine(std::string_view utf8)
{
    const std::wstring text = wide(utf8);
    OutputDebugStringW(text.c_str());
    const HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE)
        return;
    DWORD mode = 0, written = 0;
    if (GetConsoleMode(h, &mode))
        WriteConsoleW(h, text.data(), DWORD(text.size()), &written, nullptr);
    else
        WriteFile(h, utf8.data(), DWORD(utf8.size()), &written, nullptr);
}

std::filesystem::path executablePath()
{
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
        if (n == 0)
            return {};
        if (n < path.size()) {
            path.resize(n);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

std::filesystem::path executableDir() { return executablePath().parent_path(); }

void* loadLibrary(const std::filesystem::path& path)
{
    // LOAD_WITH_ALTERED_SEARCH_PATH: the library's own imports resolve in its folder first.
    HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module)
        t_lastError = GetLastError();
    return module;
}

void* librarySymbol(void* library, const char* name)
{
    return library ? reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(library), name)) : nullptr;
}

void freeLibrary(void* library)
{
    if (library)
        FreeLibrary(static_cast<HMODULE>(library));
}

std::string lastError() { return "error " + std::to_string(t_lastError); }

std::string libraryFileName(std::string_view stem) { return std::string(stem) + ".dll"; }

void setThreadName(std::string_view name) { SetThreadDescription(GetCurrentThread(), wide(name).c_str()); }

void lowerThreadPriority() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); }
void raiseThreadPriority() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL); }

uint32_t processId() { return uint32_t(GetCurrentProcessId()); }

ProcessMemory processMemory()
{
    ProcessMemory m;
    PROCESS_MEMORY_COUNTERS_EX pmc = {};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        m.residentBytes = pmc.WorkingSetSize;
        m.privateBytes = pmc.PrivateUsage;
    }
    return m;
}

void waitForDisplayFrame() {}

double msSinceProcessStart()
{
    FILETIME creation, exit, kernel, user, now;
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user))
        return 0.0;
    GetSystemTimePreciseAsFileTime(&now);
    return double(fileTimeTicks(now) - fileTimeTicks(creation)) / 10000.0;  // 100ns ticks
}

std::filesystem::path documentsDir()
{
    PWSTR documents = nullptr;
    std::filesystem::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents)) && documents)
        out = documents;
    CoTaskMemFree(documents);
    return out;
}

std::filesystem::path localCacheDir()
{
    if (wchar_t dir[MAX_PATH]; GetEnvironmentVariableW(L"FALCON_CACHE_DIR", dir, MAX_PATH) - 1u < MAX_PATH - 1u)
        return dir;
    PWSTR local = nullptr;
    std::filesystem::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local)
        out = std::filesystem::path(local) / L"Falcon";
    CoTaskMemFree(local);
    return out;
}

bool moveToTrash(const std::vector<std::filesystem::path>& paths)
{
    if (paths.empty())
        return false;
    // SHFileOperation takes full Windows paths, double-NUL terminated.
    std::wstring list;
    for (const std::filesystem::path& p : paths)
        list += p.lexically_normal().make_preferred().wstring() + L'\0';
    list += L'\0';
    SHFILEOPSTRUCTW op = {};
    op.wFunc = FO_DELETE;
    op.pFrom = list.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
}

void revealInFileBrowser(const std::filesystem::path& path)
{
    const std::wstring args = L"/select,\"" + path.lexically_normal().make_preferred().wstring() + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

FILE* openFile(const std::filesystem::path& path, const char* mode)
{
    return _wfsopen(path.c_str(), wide(mode).c_str(), _SH_DENYNO);  // shared, like fopen
}

void setEnv(const char* name, const std::string& value) { SetEnvironmentVariableW(wide(name).c_str(), wide(value).c_str()); }

bool hasEnv(const char* name) { return GetEnvironmentVariableW(wide(name).c_str(), nullptr, 0) != 0; }

}  // namespace fx::platform
