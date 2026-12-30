// Force-include for kernel/time/hrtimer.c when it is compiled into a container.
//
// The container has no clock-event device: the periodic tick thread in
// lx_timerup.c is the only thing that advances time, so there is nothing to
// switch to high resolution and nothing to program a oneshot event into.
// Compiling hrtimer.c in the LOW-RES view (no CONFIG_HIGH_RES_TIMERS, no
// CONFIG_TICK_ONESHOT) is exactly the "programmable timer absent" model the
// core is written for:
//
//   - hrtimer_switch_to_hres() is never called (hrtimer_hres_active() is
//     constant 0), so hrtimer_run_queues() always runs the low-res path that
//     expires whatever the periodic tick found due;
//   - hrtimer_interrupt()/tick_program_event()/tick_init_highres()/
//     tick_check_oneshot_change()/tick_setup_sched_timer() are not referenced
//     (that whole cluster disappears instead of becoming no-op stubs);
//   - clock_was_set()'s SMP retrigger path stays, but on one cpu the
//     smp_call_function_many() fan-out is a single inline call.
//
// No struct layout another TU sees changes: struct hrtimer and struct
// hrtimer_cpu_base are identical in both views (CONFIG_HIGH_RES_TIMERS only
// gates inline helpers and the interrupt entry points), so drivers keep the
// high-res worded headers while this one translation unit is built low-res.
//
// This is a build-time view choice, not a source patch.

#undef CONFIG_HIGH_RES_TIMERS
#undef CONFIG_TICK_ONESHOT

// end of file.
