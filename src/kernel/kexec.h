#pragma once
#include "types.h"


namespace KExec {

// Mm: memory
namespace Memory {
    void*    AllocPages(uint64_t pages);             // contiguous; a direct-map pointer (identity with kurono.directmap=0)
    void     FreePages(void* p, uint64_t pages);
    uint64_t PhysOf(void* virt);                     // va -> phys (0 if unmapped)
    bool     MapMMIO(uint64_t paddr, uint64_t bytes, uint64_t flags);
    uint64_t FreeBytes();                            // free physical memory
}

// Ps: process
namespace Process {
    uint32_t CurrentPid();
    // spawn a kernel worker thread (wraps the scheduler). returns true on success.
    typedef void (*Worker)();
    bool     SpawnWorker(const char* name, Worker fn, int stack_kb);
    void     Yield();
    void     SleepMs(uint32_t ms);
}

// Io: i/o (routes to the IRP executive)
namespace IO {
    // synchronous block read/write through the IRP stack by device name. returns
    // bytes transferred, or <0 on error.
    int64_t  ReadBlocks(const char* device, uint64_t lba, uint32_t count, void* buf);
    int64_t  WriteBlocks(const char* device, uint64_t lba, uint32_t count, const void* buf);
}

// Se: security (routes to KEN)
namespace Security {
    enum Cap { CAP_NETWORK = 1, CAP_FILESYSTEM = 2, CAP_GUI = 4, CAP_HARDWARE = 8 };
    // is the current session permitted `cap` right now?
    bool     CheckCapability(uint32_t cap);
    // current privilege level (0=guest,1=user,2=admin/root) from KEN.
    int      CurrentLevel();
}

// Cm: config (the "registry")
namespace Config {
    bool        SetString(const char* key, const char* value);
    const char* GetString(const char* key, const char* def);
    bool        SetU64(const char* key, uint64_t value);
    uint64_t    GetU64(const char* key, uint64_t def);
}

// lifecycle / status
void Init();
int  Status(char* out, int mx);

}  // namespace KExec

// end of file.
