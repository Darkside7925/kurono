#pragma once
/* Minimal freestanding <errno.h> for the vendored lwext4 build.
 * The kernel build sets CONFIG_HAVE_OWN_ERRNO=1, so lwext4 uses the error
 * codes in its own ext4_errno.h and never includes this header. It exists
 * only so a stray include cannot pick up a host libc header. */
