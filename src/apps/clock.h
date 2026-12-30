#pragma once
// the Clock app (alarms, timers, stopwatch, world clock) is a libkurono-ui app: apps/clock.cpp builds
// into the kernel and as the ring-3 /system/apps/clock. this opens one in-kernel window. (clock-sn)
int kui_launch_clock();
// end (clock-sn)
