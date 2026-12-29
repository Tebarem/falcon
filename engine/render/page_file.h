#pragma once

#include <cstdint>

struct SDL_AsyncIO;
struct SDL_AsyncIOQueue;

namespace fx {

// A file read in pieces, any number at once, without waiting for them: a scene's texture pages (.fvt, hundreds of
// megabytes). In a browser it is not among the program's files but stays on the server, cut into parts: each
// piece is a range request.
class PageFile {
public:
    ~PageFile() { close(); }

    bool open(const char* path);
    void close();  // (waits for the reads started)

    // `count` pieces of `bytes` each, one after another into `out`; waits for them.
    bool read(void* out, const uint64_t* offsets, uint32_t count, uint32_t bytes);

    // Starts reading a piece into `out`, which stays until finished() names `id`.
    bool start(void* out, uint64_t offset, uint32_t bytes, uint32_t id);
    // A read that ended since the last call: which, and whether all of it came.
    bool finished(uint32_t& id, bool& complete);

private:
#if defined(__EMSCRIPTEN__)
    int file_ = 0;
#else
    SDL_AsyncIO* file_ = nullptr;
    SDL_AsyncIOQueue* queue_ = nullptr;
#endif
    uint32_t pending_ = 0;  // started reads finished() has not given yet
};

}  // namespace fx
