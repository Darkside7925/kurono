// Force-include for kernel/time/timer.c when it is compiled into a container.
//
// The container has no /proc, so timer.c's timer_migration sysctl table is
// dead weight: with CONFIG_SYSCTL undefined the whole block compiles out and
// the core stops needing register_sysctl_sz, proc_dointvec_minmax and the
// sysctl_vals data table. Only this translation unit sees the undef, and
// nothing timer.c shares with another TU changes layout under CONFIG_SYSCTL.
//
// This is a build-time view choice, not a source patch.

#undef CONFIG_SYSCTL

// end of file.
