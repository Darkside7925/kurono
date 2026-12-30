// lx_emul core: logging, the unimplemented trap, and the module registry.
// This is hand-written shim surface. Everything a driver needs that is NOT in
// here gets an auto-generated aborting stub (see tools/gen_stubs.sh), so the
// container always links and always names the next gap at runtime.
//
// end

#include "lx_emul.h"

#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <pthread.h>

// logging
// fd 2 is com1 under Kurono. write() directly - no stdio, because a driver can
// abort from a context where buffered output would be lost.
// one lock for all logging: multi-chunk driver printk lines must not interleave
// with another thread's line, or a fault dump becomes unreadable.
static pthread_mutex_t g_log_lock;
static pthread_once_t g_log_once = PTHREAD_ONCE_INIT;
static void lx_log_lock_init(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_log_lock, &a);
    pthread_mutexattr_destroy(&a);
}
void lx_log_lock(void) { pthread_once(&g_log_once, lx_log_lock_init); pthread_mutex_lock(&g_log_lock); }
void lx_log_unlock(void) { pthread_mutex_unlock(&g_log_lock); }

void lx_log(const char* s) {
    if (!s) return;
    size_t n = strlen(s);
    if (!n) return;
    lx_log_lock();
    (void)!write(2, s, n);
    lx_log_unlock();
}

void lx_log_u(unsigned long v) {
    char b[24];
    int n = 0;
    char t[24];
    int k = 0;
    if (v == 0) t[k++] = '0';
    while (v) { t[k++] = (char)('0' + (v % 10)); v /= 10; }
    while (k) b[n++] = t[--k];
    (void)!write(2, b, (size_t)n);
}

// hex, full width: at least 8 nibbles, 16 when the value needs them. the old
// printer truncated to 4 nibbles and made a real BAR look unassigned.
void lx_log_hex(unsigned long v) {
    static const char d[] = "0123456789abcdef";
    char b[20];
    int n = 0;
    int top = (v >> 32) ? 60 : 28;
    b[n++] = '0'; b[n++] = 'x';
    for (int i = top; i >= 0; i -= 4) b[n++] = d[(v >> i) & 0xF];
    (void)!write(2, b, (size_t)n);
}

void lx_log_line(const char* s) {
    lx_log(s);
    lx_log("\n");
}

// generated-stub visibility: one [kld-stub] line per symbol, not per call, so the
// probe can follow the card's init path.
void lx_stub_note(const char* sym) {
    static const char* seen[512];
    static int n;
    if (!sym) return;
    for (int i = 0; i < n; i++)
        if (seen[i] == sym || (seen[i] && strcmp(seen[i], sym) == 0))
            return;
    if (n < (int)(sizeof(seen) / sizeof(seen[0])))
        seen[n++] = sym;
    lx_log("[kld-stub] ");
    lx_log_line(sym);
}

// the unimplemented trap is deliberately loud and fatal: it names the missing symbol
// and stops. _exit(42) rather than abort() keeps signal and coredump noise out of the
// serial log and makes the exit code greppable.
__attribute__((noreturn)) void lx_unimpl(const char* sym) {
    lx_log("\n[lx_emul] LX_UNIMPL: ");
    lx_log(sym ? sym : "(null)");
    lx_log("\n[lx_emul] this symbol is referenced by the driver but not implemented.\n");
    lx_log("[lx_emul] container aborting (rc=42)\n");
    _exit(42);
}

// module registry
// upstream module_init() puts a pointer in a linker section. we cannot use that
// mechanism reliably in a userspace ELF, so the build redefines module_init to
// emit a constructor that calls lx_register_init instead. same ordering
// guarantee (registration order == declaration order within a TU).
struct lx_call {
    void* fn;
    const char* name;
};

static struct lx_call g_inits[LX_MAX_INITCALLS];
static int g_init_n = 0;
static struct lx_call g_exits[LX_MAX_INITCALLS];
static int g_exit_n = 0;

void lx_register_init(lx_initcall_t fn, const char* name) {
    if (g_init_n >= LX_MAX_INITCALLS) {
        lx_log_line("[lx_emul] too many initcalls - raise LX_MAX_INITCALLS");
        return;
    }
    g_inits[g_init_n].fn = (void*)fn;
    g_inits[g_init_n].name = name ? name : "?";
    g_init_n++;
}

void lx_register_exit(lx_exitcall_t fn, const char* name) {
    if (g_exit_n >= LX_MAX_INITCALLS) return;
    g_exits[g_exit_n].fn = (void*)fn;
    g_exits[g_exit_n].name = name ? name : "?";
    g_exit_n++;
}

int lx_initcall_count(void) { return g_init_n; }

int lx_run_initcalls(void) {
    int ok = 0;
    for (int i = 0; i < g_init_n; i++) {
        lx_log("[lx_emul] module_init -> ");
        lx_log_line(g_inits[i].name);
        lx_initcall_t f = (lx_initcall_t)g_inits[i].fn;
        int rc = f ? f() : -1;
        lx_log("[lx_emul] module_init ");
        lx_log(g_inits[i].name);
        lx_log(" returned ");
        if (rc < 0) { lx_log("-"); lx_log_u((unsigned long)(-rc)); }
        else        { lx_log_u((unsigned long)rc); }
        lx_log("\n");
        if (rc == 0) ok++;
    }
    return ok;
}

void lx_run_exitcalls(void) {
    // reverse order, like the kernel's module teardown.
    for (int i = g_exit_n - 1; i >= 0; i--) {
        lx_log("[lx_emul] module_exit -> ");
        lx_log_line(g_exits[i].name);
        lx_exitcall_t f = (lx_exitcall_t)g_exits[i].fn;
        if (f) f();
    }
}

// the family test handshake a family that has to tell the kernel-side [kldtest] runner what happened
// writes its verdict to /tmp/<family>.result. A Linux process's /tmp is kvfs /system/tmp under Kurono,
// which the kernel can read after the container has finished. Kernel-context test code cannot call
// libc, so this lives in the userspace half and is called through this seam.

// register-model nic families: model:r8169, model:igc, model:tg3,
// model:atlantic, model:alx.
int lx_nic_model_active(void)
{
    static const char *const names[] = { "r8169", "igc", "tg3", "atlantic", "alx", NULL };
    const char *n = lx_nic_model_name();
    if (!n)
        return 0;
    for (int i = 0; names[i]; i++) {
        const char *a = n, *b = names[i];
        while (*a && *a == *b) { a++; b++; }
        if (!*a && !*b)
            return 1;
    }
    return 0;
}

const char *lx_nic_model_name(void)
{
    for (int i = 1; i < lx_main_argc; i++) {
        const char *a = lx_main_argv[i];
        if (!a)
            continue;
        const char *p = "model:";
        while (*p && *a == *p) { a++; p++; }
        if (!*p)
            return a;
    }
    return NULL;
}

#ifndef KLD_DRIVER_NAME
#define KLD_DRIVER_NAME "unknown"
#endif

void lx_result_named(const char *family, const char *s)
{
    char path[64];
    int o = 0;
    const char *a = "/tmp/";
    while (*a && o < (int)sizeof(path) - 8)
        path[o++] = *a++;
    if (family)
        for (const char *p = family; *p && o < (int)sizeof(path) - 8; p++)
            path[o++] = *p;
    path[o++] = '.'; path[o++] = 'r'; path[o++] = 'e'; path[o++] = 's';
    path[o++] = 'u'; path[o++] = 'l'; path[o++] = 't'; path[o] = 0;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return;
    size_t n = s ? strlen(s) : 0;
    if (n)
        (void)!write(fd, s, n);
    close(fd);
}

// the one-argument form, kept for the first families. It follows KLD_DRIVER_NAME, so sof,
// sndusb and usbserial each write their own /tmp/<family>.result.
void lx_result(const char *s)
{
    lx_result_named(KLD_DRIVER_NAME, s);
}

// end of file.
