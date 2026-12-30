#ifndef KURONO_LD_KURONO_H
#define KURONO_LD_KURONO_H


#include "../kernel/types.h"

struct Process;

namespace LdKurono {

    // free a dead process's linker state and libraries (call after its address space is gone)
    void ReleaseProcess(Process* p);
    // where image i of a process lies (0 = its program, then the libraries). false: no
    // such image. munmap needs it: these pages are in no region.
    bool ImageSpan(Process* p, int i, uint64_t* lo, uint64_t* hi);

    // public flag bits used by Dlopen / search

    enum DlOpenFlags : uint32_t {
        RTLD_LAZY     = 0x00001,
        RTLD_NOW      = 0x00002,
        RTLD_NOLOAD   = 0x00004,
        RTLD_DEEPBIND = 0x00008,
        RTLD_GLOBAL   = 0x00100,
        RTLD_LOCAL    = 0x00000,
        RTLD_NODELETE = 0x01000,
    };

    // Pseudo-handles for Dlsym.
    inline void* const RTLD_DEFAULT = (void*)0;
    inline void* const RTLD_NEXT    = (void*)(intptr_t)-1;

    // LD_DEBUG bit mask
    enum DebugChannel : uint32_t {
        DBG_FILES    = 1 << 0,
        DBG_LIBS     = 1 << 1,
        DBG_SYMBOLS  = 1 << 2,
        DBG_RELOC    = 1 << 3,
        DBG_VERSIONS = 1 << 4,
        DBG_BINDINGS = 1 << 5,
        DBG_STATS    = 1 << 6,
        DBG_ALL      = 0xFFFFFFFFu,
    };

    // limits
    constexpr int LDK_MAX_LIBS_PER_PROC = 256;
    constexpr int LDK_MAX_LIBS_GLOBAL   = 1024;
    constexpr int LDK_MAX_DEPS          = 64;
    constexpr int LDK_MAX_SEARCHPATHS   = 32;
    constexpr int LDK_MAX_PRELOADS      = 16;
    constexpr int LDK_SONAME_LEN        = 96;
    constexpr int LDK_PATH_LEN          = 256;

    // public init
    void Init();

    // Map a vDSO page into a process address space.  Called by the
    // executor right after creating the user address space and before
    // pushing auxv onto the stack.  Returns the user-mode vDSO base.
    uint64_t MapVDSO(Process* proc);

    // Entry point used by execve when the main binary declares
    // PT_INTERP.  Loads the binary, the linker, all DT_NEEDED libraries,
    // applies relocations, builds the auxv on the stack, and returns
    // the entry point that should be jumped to (which is the linker's
    // _start, not the binary's).
    //
    //   image      - bytes of the main binary
    //   image_size - length
    //   path       - vfs path used for AT_EXECFN
    //   argv,envp  - NULL-terminated string vectors
    //   uid,gid    - owner ids for security checks
    //   out_entry  - on success, ELF entry point to jump to
    //   out_rsp    - on success, user RSP after auxv push
    //
    // Returns true on success, false on any fatal load error (the
    // process should be torn down).
    bool ExecPIE(Process* proc,
                 const uint8_t* image, uint64_t image_size,
                 const char* path,
                 const char* const* argv,
                 const char* const* envp,
                 uint32_t uid, uint32_t gid,
                 uint64_t* out_entry,
                 uint64_t* out_rsp,
                 bool borrow_image = false);

    // runtime API
    // dlopen - returns an opaque handle (>0) or 0 on error.  Call
    // Dlerror() for details.
    void* Dlopen(Process* proc, const char* file, uint32_t flags);
    int   Dlclose(Process* proc, void* handle);

    // dlsym - find `name` in `handle` (or any global lib if handle ==
    // RTLD_DEFAULT).  Returns the resolved user-mode address or 0.
    uint64_t Dlsym (Process* proc, void* handle, const char* name);
    uint64_t Dlvsym(Process* proc, void* handle, const char* name,
                    const char* version);

    // dladdr - `addr` must be a user-mode address inside one of the
    // process's loaded libraries.  Fills out the dl_info-style fields.
    struct DlInfo {
        const char* dli_fname;   // pathname of object
        uint64_t    dli_fbase;   // base address
        const char* dli_sname;   // nearest symbol name (may be null)
        uint64_t    dli_saddr;   // exact address of dli_sname
    };
    bool Dladdr(Process* proc, uint64_t addr, DlInfo* out);

    // Last error string - thread-local in glibc, here per-process.
    const char* Dlerror(Process* proc);

    // Issue a debug notification that GDB sets a breakpoint on.  Called
    // by Dlopen / Dlclose so the debugger can rescan the loaded libs.
    void DlDebugStateNotify();

    // Returns true if the named library is already loaded into proc.
    bool IsLoaded(Process* proc, const char* soname);

    // Stats / diagnostics
    int  LoadedCount(Process* proc);
    void DumpMaps(Process* proc, char* out, int max_len);
}

#endif
