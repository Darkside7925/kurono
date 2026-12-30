// The shim has no per-CPU allocator and no netdev tracker allocations; use
// the plain dev_refcnt path instead. This is a build-time ABI choice, not a
// source patch.
#undef CONFIG_PCPU_DEV_REFCNT
#undef CONFIG_NET_DEV_REFCNT_TRACKER

// the container runs in ring 3, where kernel %gs per-cpu accesses depend on a user gs base
// kurono does not reliably preserve; preempt_count read as 0x7fffffc9. compile the absolute
// percpu path instead, which matches one cpu.
#undef CONFIG_CC_HAS_NAMED_AS
#undef CONFIG_USE_X86_SEG_SUPPORT

// the container provides the clk consumer API (lx_clk.c).
#define CONFIG_HAVE_CLK 1
