// forced into nouveau's rm/r535/rpc.c only (nouveau.mk). its two wait loops count
// rounds of usleep_range(1, 2), 4 s meant as 4 million rounds. one round takes
// 50 us and more here, so a silent gsp would hold every caller for minutes. count
// the time that really passed instead: ptime and time are the loops' own
// counters, the names below only fill in the one a loop does not have.
#pragma once
#include <linux/delay.h>
#include <linux/ktime.h>

void lx_nv_wait(int *left);

static int lx_nv_none;
static int *ptime __maybe_unused = &lx_nv_none;
static int time __maybe_unused;

#undef usleep_range
#define usleep_range(a, b) lx_nv_wait(ptime != &lx_nv_none ? ptime : &time)
