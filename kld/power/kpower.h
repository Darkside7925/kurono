#pragma once
// kpower is the poll-only battery/ac/lid translator.
int kpower_args(void);      // 1 when the container was started with --power [seconds]
int kpower_start(void);     // bring up battery.c / ac.c and the 5 s poller
int kpower_only(void);      // 1 with --power-only: no touchpad drivers
void kpower_wait(void);     // block until the --power run time is over (never for 0)
// end of file.
