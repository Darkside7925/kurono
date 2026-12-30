#include "display.h"
#include "../hal/hal.h"

void DisplayController::WaitVSync() {
    // input status register 1 (0x3da/color). bit 3 = vertical retrace.
    // Modern EFI/non-VGA GPUs do not wire 0x3da; the port reads 0xff or
    // 0x00 in those cases. We do a quick probe and bail out - falling back
    // to the caller's frame-pacing yield path is far better than burning
    // a million cycles in a tight loop on real hardware.
    static bool vsync_dead = false;
    if (vsync_dead) return;

    uint8_t probe = HAL::InByte(0x3DA);
    if (probe == 0xFF || probe == 0x00) {
        vsync_dead = true;
        return;
    }

    volatile int timeout = 100000;
    while ((HAL::InByte(0x3DA) & 0x08) && --timeout > 0);
    if (timeout <= 0) { vsync_dead = true; return; }

    timeout = 100000;
    while (!(HAL::InByte(0x3DA) & 0x08) && --timeout > 0);
    if (timeout <= 0) { vsync_dead = true; return; }
}
