// lx_crypto_shim: the few kernel facilities the upstream crypto core uses
// that the container does not otherwise provide.
//
// this is a binding file, not a crypto implementation: every algorithm and
// template comes from the unmodified tree (see CRYPTOLIB in kld/Makefile).
// what lives here is module reference counting (the crypto registry refuses to
// hand out an algorithm whose owner cannot be referenced), the /proc/crypto
// registration (the container has no procfs, so it is a documented no-op) and
// the kthread exit the cryptomgr probe thread needs.

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/seq_file.h>
#include <linux/init.h>
#include <linux/completion.h>

// musl entry point, declared by hand: including <pthread.h> here would collide
// with the kernel headers.
extern void pthread_exit(void *ret) __attribute__((noreturn));

// one module exists in a container and the crypto registry holds a reference
// around every probe. this function ends only the shim thread, not the container.
void __module_put_and_kthread_exit(struct module *module, long code)
{
    module_put(module);
    pthread_exit((void *)code);
}

// module autoload
// moved to lx_misc.c so every family has it, not only the crypto ones.

// crypto_larval_wait() waits for the template probe with the killable variant.
// a container signal is not a thing here, so this is the plain timed wait.
long wait_for_completion_killable_timeout(struct completion *x, unsigned long timeout)
{
    return (long)wait_for_completion_timeout(x, timeout);
}

// the container has no procfs, so the crypto debugging file is a no-op. seq_printf
// still comes from the linked upstream seq_file.
void crypto_init_proc(void)
{
}

void crypto_exit_proc(void)
{
}

// end of file.
