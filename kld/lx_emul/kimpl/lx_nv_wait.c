// see lx_nv_wait.h
#ifdef KLD_LX618
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include "lx_kshim.h"

int lx_nv_serving;            // set by the family once the card is up
bool lx_nv_silent;

// one round of a wait: short at first, a gsp answer often takes only some
// microseconds. *left loses one per 2 us that passed, 1 is the last round.
void lx_nv_wait(int *left)
{
    static __thread int round;
    static __thread s64 last_end;
    s64 t0 = ktime_get_ns(), used;

    if (t0 - last_end > 20000)
        round = 0;                       // a new wait, not the next round
    if (round++ < 100)
        udelay(2);
    else
        usleep_range(50, 100);
    last_end = ktime_get_ns();
    used = (last_end - t0) / 2000;
    // a pause of the whole machine or of this thread is not silence: the answer may be there
    // since long, so one round never costs more than 10 ms and the queue is read again.
    if (used > 5000)
        used = 5000;
    if (lx_nv_silent)
        used = *left;                    // it is gone: no second long wait
    if (used > 1)
        *left = *left > used ? *left - (int)used + 1 : 1;
    if (*left > 1 || lx_nv_silent)
        return;
    lx_nv_silent = true;
    lx_log("[kld-nouveau] the gsp does not answer any more\n");
    if (lx_nv_serving) {
        // there is no way back from this without a card reset, which nouveau
        // does not have. leaving lets kurono cut the card off and programs fall
        // back to software drawing.
        lx_log("[kld-nouveau] giving the card up\n");
        lx_os_exit(5);
    }
}
#endif
// end of file.
