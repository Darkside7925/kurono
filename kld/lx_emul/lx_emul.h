// lx_emul is the KLD shim surface, the Linux internal API emulation layer. It lets an unmodified Linux
// driver run inside a Kurono userspace container process. The design is in
// feats/kld-linux-driver-compat/readme.md. The Kurono kernel never links any of this, and that is what
// the design depends on. Every symbol a driver references must exist, so the container links.

#ifndef KLD_LX_EMUL_H
#define KLD_LX_EMUL_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// logging
// everything the container says goes to fd 2, which Kurono wires to com1, so a
// headless boot log is the primary debugging surface.
void lx_log(const char* s);
void lx_log_lock(void);
extern int lx_main_argc;
extern char **lx_main_argv;
void lx_log_unlock(void);
void lx_log_u(unsigned long v);
void lx_log_line(const char* s);
void lx_stub_note(const char* sym);
void lx_log_hex(unsigned long v);

// a register-model nic container (model:<family> in argv). dma stays inside
// the process and pci irqs are software lines.
int lx_nic_model_active(void);
const char *lx_nic_model_name(void);

// test-only: arm the negative iommu test (kurono.kld.iommutest=1). the next
// RX-direction dma map returns the kernel canary address.
void lx_dma_iommu_test_arm(void);

// KLD_STATS=1: per-shim-thread wait/yield instrumentation (lx_sched.c).
//
void lx_stats_start(void);

// the trap for unimplemented symbols. It aborts the container with the symbol
// name. Reaching it means the loader, the link and the call path all worked, and
// the name says what to implement next.
__attribute__((noreturn)) void lx_unimpl(const char* sym);

#define LX_UNIMPL(name) lx_unimpl(name)

// a generated stub body. kept as a macro so the generator output stays tiny and
// greppable.
// a stub names itself once, then aborts: M2 uses the [kld-stub] lines to see
// exactly which unimplemented symbol the real card reached, in order.
#define LX_STUB(sym) void sym(void) { lx_stub_note(#sym); lx_unimpl(#sym); }

// module registration
// Linux drivers register their entry points with module_init()/module_exit(),
// which upstream expands into a special ELF section. We cannot rely on that in
// a userspace container, so the build defines module_init/module_exit to
// register into this table instead, and the container walks it.
typedef int  (*lx_initcall_t)(void);
typedef void (*lx_exitcall_t)(void);

#define LX_MAX_INITCALLS 32

void lx_register_init(lx_initcall_t fn, const char* name);
void lx_register_exit(lx_exitcall_t fn, const char* name);

// run every registered module_init in registration order. returns the number
// that returned 0, and logs each one's name + result.
int  lx_run_initcalls(void);
void lx_run_exitcalls(void);

// how many initcalls were registered - lets the container distinguish "the
// driver's constructor never ran" from "it ran and failed".
int  lx_initcall_count(void);

#ifdef __cplusplus
}
#endif

#endif  // KLD_LX_EMUL_H
// end of file.
