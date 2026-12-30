// lx_emul shim override for <asm/bug.h>.
//
// x86 WARN() ends in ud2, which is SIGILL in a ring-3 container. Containers
// must be able to warn and continue (the upstream ida selftest deliberately
// warns about an unallocated id), and M2 needs the exact site of every warning.
// BUG() stays fatal but reports the same way before dying.
//
// end

#ifndef LX_SHIM_ASM_BUG_H
#define LX_SHIM_ASM_BUG_H

#include_next <asm/bug.h>

void lx_warn_site(const char *file, int line, const char *func);
__attribute__((noreturn)) void lx_bug_site(const char *file, int line, const char *func);

#undef __WARN_FLAGS
#define __WARN_FLAGS(flags) do { \
    (void)(flags); \
    lx_warn_site(__FILE__, __LINE__, __func__); \
} while (0)

#undef BUG
#define BUG() do { \
    lx_bug_site(__FILE__, __LINE__, __func__); \
} while (0)

#endif

// end of file.
