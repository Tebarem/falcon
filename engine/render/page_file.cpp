#include "render/page_file.h"

#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#else
#include <SDL3/SDL.h>
#endif

namespace fx {

#if defined(__EMSCRIPTEN__)

// Module.pageFiles[file]: {url, done: [id, complete, ...]}. The main thread only: it owns the page's JavaScript.

EM_JS(int, pageFileOpen, (const char* path), {
    const files = Module.pageFiles || (Module.pageFiles = [null]);
    files.push({url: "." + UTF8ToString(path), done: []});  // ("/Game/...": from the page's folder)
    return files.length - 1;
});

EM_JS(void, pageFileClose, (int file), { Module.pageFiles[file] = null; });

EM_JS(void, pageFileStart, (int file, void* out, double offset, int bytes, int id), {
    const f = Module.pageFiles[file];
    const kPart = 8388608;  // (tools/web/pack_game.py cuts the file into parts of that size)
    const attempt = async (left) => {
        try {
            const parts = [];
            for (let at = offset; at < offset + bytes;) {
                const part = Math.floor(at / kPart), from = at - part * kPart, size = Math.min(offset + bytes - at, kPart - from);
                const url = `${f.url}.${String(part).padStart(3, "0")}`;
                const reply = await fetch(url, {headers: {Range: `bytes=${from}-${from + size - 1}`}});
                if (reply.status !== 206)
                    throw new Error(`${url}: ${reply.status} (the server must answer range requests)`);
                const data = new Uint8Array(await reply.arrayBuffer());
                if (data.length !== size)
                    throw new Error(`${url}: ${data.length} of ${size} bytes`);
                parts.push([data, at - offset]);
                at += size;
            }
            for (const [data, at] of parts)
                HEAPU8.set(data, out + at);
            f.done.push(id, 1);
        } catch (error) {
            if (left > 0)
                return attempt(left - 1);
            console.warn(String(error));
            f.done.push(id, 0);
        }
    };
    attempt(2);
});

// The next finished read's id * 2 + complete, or -1.
EM_JS(int, pageFileFinished, (int file), {
    const done = Module.pageFiles[file].done;
    if (!done.length)
        return -1;
    const id = done.shift();
    return id * 2 + done.shift();
});

EM_ASYNC_JS(void, pageFileWait, (), { await new Promise((resolve) => setTimeout(resolve, 1)); });

bool PageFile::open(const char* path)
{
    close();
    file_ = pageFileOpen(path);
    return true;  // (the first read tells whether it is there)
}

void PageFile::close()
{
    if (!file_)
        return;
    uint32_t id;
    bool complete;
    while (pending_)
        if (!finished(id, complete))
            pageFileWait();
    pageFileClose(file_);
    file_ = 0;
}

bool PageFile::read(void* out, const uint64_t* offsets, uint32_t count, uint32_t bytes)
{
    if (!file_)
        return false;
    for (uint32_t i = 0; i < count; ++i)
        start(static_cast<uint8_t*>(out) + size_t(i) * bytes, offsets[i], bytes, i);
    bool all = true, complete = false;
    for (uint32_t id; pending_;) {
        if (finished(id, complete))
            all = all && complete;
        else
            pageFileWait();
    }
    return all;
}

bool PageFile::start(void* out, uint64_t offset, uint32_t bytes, uint32_t id)
{
    if (!file_)
        return false;
    pageFileStart(file_, out, double(offset), int(bytes), int(id));
    ++pending_;
    return true;
}

bool PageFile::finished(uint32_t& id, bool& complete)
{
    const int r = file_ && pending_ ? pageFileFinished(file_) : -1;
    if (r < 0)
        return false;
    --pending_;
    id = uint32_t(r) / 2;
    complete = r & 1;
    return true;
}

#else

bool PageFile::open(const char* path)
{
    close();
    file_ = SDL_AsyncIOFromFile(path, "r");
    queue_ = file_ ? SDL_CreateAsyncIOQueue() : nullptr;
    if (!queue_)
        close();
    return file_ != nullptr;
}

void PageFile::close()
{
    SDL_AsyncIOOutcome o;
    for (; pending_ > 0; --pending_)
        SDL_WaitAsyncIOResult(queue_, &o, -1);
    if (file_ && queue_) {
        SDL_CloseAsyncIO(file_, false, queue_, nullptr);
        SDL_WaitAsyncIOResult(queue_, &o, -1);
    } else if (SDL_AsyncIOQueue* q = file_ ? SDL_CreateAsyncIOQueue() : nullptr) {
        SDL_CloseAsyncIO(file_, false, q, nullptr);
        SDL_WaitAsyncIOResult(q, &o, -1);
        SDL_DestroyAsyncIOQueue(q);
    }
    if (queue_)
        SDL_DestroyAsyncIOQueue(queue_);
    file_ = nullptr;
    queue_ = nullptr;
}

bool PageFile::read(void* out, const uint64_t* offsets, uint32_t count, uint32_t bytes)
{
    // (at start-up, before any other read: tens of KB each)
    if (!file_ || pending_)
        return false;
    for (uint32_t i = 0; i < count; ++i)
        if (!start(static_cast<uint8_t*>(out) + size_t(i) * bytes, offsets[i], bytes, i))
            return false;  // (close() waits for those started)
    bool all = true;
    for (; pending_ > 0; --pending_) {
        SDL_AsyncIOOutcome o;
        all = SDL_WaitAsyncIOResult(queue_, &o, -1) && o.result == SDL_ASYNCIO_COMPLETE && o.bytes_transferred == bytes && all;
    }
    return all;
}

bool PageFile::start(void* out, uint64_t offset, uint32_t bytes, uint32_t id)
{
    if (!file_ || !SDL_ReadAsyncIO(file_, out, offset, bytes, queue_, reinterpret_cast<void*>(uintptr_t(id))))
        return false;
    ++pending_;
    return true;
}

bool PageFile::finished(uint32_t& id, bool& complete)
{
    SDL_AsyncIOOutcome o;
    if (!pending_ || !SDL_GetAsyncIOResult(queue_, &o))
        return false;
    --pending_;
    id = uint32_t(uintptr_t(o.userdata));
    complete = o.result == SDL_ASYNCIO_COMPLETE && o.bytes_transferred == o.bytes_requested;
    return true;
}

#endif

}  // namespace fx
