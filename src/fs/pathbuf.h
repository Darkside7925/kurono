#pragma once
#include "../kernel/heap.h"

// heap-backed path buffer so 4 KB path work never sits on a kernel stack.
// cached 4 KiB blocks keep the hot path syscalls off the heap
void* pathbuf_alloc(int n);
void pathbuf_free(void* p, int n);
class PathBuf {
public:
    char* p;
    int cap;
    explicit PathBuf(int n = 4096) : p((char*)pathbuf_alloc(n)), cap(p ? n : 0) {
        if (p) p[0] = 0;
    }
    ~PathBuf() { if (p) pathbuf_free(p, cap); }
    PathBuf(const PathBuf&) = delete;
    PathBuf& operator=(const PathBuf&) = delete;
    operator char*() const { return p; }
    bool ok() const { return p != nullptr; }
};

static inline bool path_copy(char* dst, int cap, const char* src) {
    if (!dst || cap <= 0) return false;
    int i = 0;
    if (src) while (src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
    return !src || src[i] == 0;
}

// lazily allocated heap path buffer for cold paths
class HeapPath {
public:
    char* p;
    int cap;
    HeapPath() : p(nullptr), cap(0) {}
    ~HeapPath() { if (p) pathbuf_free(p, cap); }
    HeapPath(const HeapPath&) = delete;
    HeapPath& operator=(const HeapPath&) = delete;
    bool alloc(int n = 4096) {
        if (p) return true;
        if (n <= 0) return false;
        p = (char*)pathbuf_alloc(n);
        if (p) { cap = n; p[0] = 0; }
        return p != nullptr;
    }
    operator char*() const { return p; }
};
