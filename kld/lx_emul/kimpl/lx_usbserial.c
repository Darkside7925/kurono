// lx_emul: the container side of the usb-serial receive proof (kld_usb item 2).
//
// The unmodified ftdi_sio pushes received bulk data into the TTY core through
// the inline tty_insert_flip_string_fixed_flag(), which calls
// __tty_insert_flip_string_flags(). This file wraps that exact call (linker
// --wrap, the driver source stays untouched): the real function still runs, so
// the container's own n_tty sees every byte exactly as on a machine, and a copy
// of the bytes lands in a small buffer the family's test can inspect.
//
// The bytes come from the QEMU -device usb-serial chardev, which the rig backs
// with a host echo server. So finding our own transmitted line back in this
// buffer proves BOTH directions: the write left the guest (the host had to see
// it to echo it) and the echo came back through the bulk-in URB path.
//

#include <linux/kernel.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/types.h>

#include "lx_kshim.h"

// the real symbol the linker redirects (LDWRAP_usbserial in kld/Makefile).
size_t __real___tty_insert_flip_string_flags(struct tty_port *port, const u8 *chars,
                                             const u8 *flags, bool mutable_flags,
                                             size_t size);

#define LX_TTYRX_CAP 512
static u8 g_rx[LX_TTYRX_CAP];
static volatile unsigned int g_rx_len;
static volatile unsigned int g_rx_total;

size_t __wrap___tty_insert_flip_string_flags(struct tty_port *port, const u8 *chars,
                                             const u8 *flags, bool mutable_flags,
                                             size_t size)
{
    // copy BEFORE the real call: the core may consume/rewrite the buffer. keep
    // the first CAP bytes; a test line is far shorter than that.
    if (chars && size) {
        unsigned int n = g_rx_len;
        for (size_t i = 0; i < size && n < LX_TTYRX_CAP - 1; i++)
            g_rx[n++] = chars[i];
        __atomic_store_n(&g_rx_len, n, __ATOMIC_RELEASE);
        __atomic_add_fetch(&g_rx_total, (unsigned int)size, __ATOMIC_RELAXED);
    }
    return __real___tty_insert_flip_string_flags(port, chars, flags, mutable_flags,
                                                 size);
}

unsigned int lx_ttyrx_total(void)
{
    return __atomic_load_n(&g_rx_total, __ATOMIC_ACQUIRE);
}

// append the captured bytes (NUL terminated) to out; returns the length.
int lx_ttyrx_copy(char *out, int max)
{
    unsigned int n = __atomic_load_n(&g_rx_len, __ATOMIC_ACQUIRE);
    int i;
    if (!out || max <= 0)
        return 0;
    if (n > LX_TTYRX_CAP - 1)
        n = LX_TTYRX_CAP - 1;
    if ((int)n > max - 1)
        n = (unsigned int)(max - 1);
    for (i = 0; i < (int)n; i++)
        out[i] = (char)g_rx[i];
    out[i] = 0;
    return i;
}

// end of file.
