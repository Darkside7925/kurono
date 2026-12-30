// in-container drm client. Everything here uses the upstream drm_client api and dumb
// buffers, so cirrus and i915 take the same path.

#pragma once

struct drm_device;

// attach a client to a registered device and commit the preferred mode with
// one dumb framebuffer. returns 0 or a negative errno.
int kdrm_client_setup(struct drm_device *dev);

// d1 verification only: draw the deterministic pattern, flush it, hold it for
// a screendump, then run 120 moving-block frames.
int kdrm_client_test_pattern(void);

// d2: attach the display bridge, report the mode list and start serving the
// kernel's damage frames. returns 0 when the bridge owns the client, negative
// when the boot flag is off (caller falls back to the d1 pattern).
int kdrm_client_serve_enable(void);

// end of file.
