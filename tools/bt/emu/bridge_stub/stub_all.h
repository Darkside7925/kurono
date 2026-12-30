#pragma once
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <condition_variable>
#include "stub_usb.h"

uint64_t KernelPhysOf(const void* p);
namespace PMM { void* AllocBytes(uint32_t n); void FreeBytes(void* p, uint32_t n); }
namespace SerialLogger { void Log(const char*); void LogDec(int); }
namespace Timer { uint64_t GetRealMs64(); }
struct Spinlock { std::mutex m; };
struct SpinLockGuard {
    std::lock_guard<std::mutex> g;
    explicit SpinLockGuard(Spinlock& l) : g(l.m) {}
};
namespace UAccess {
extern std::mutex g_mu;
extern std::condition_variable g_cv;
extern bool g_block_copy_from;
extern bool g_block_copy_to;
extern bool g_copy_in_blocked;
extern bool g_copy_out_blocked;
extern bool g_allow_copy_out_block;
extern uint64_t g_block_src;
bool CopyFromUser(void* dst, uint64_t src, uint64_t n);
bool CopyToUser(uint64_t dst, const void* src, uint64_t n);
}
