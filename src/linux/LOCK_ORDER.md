# Kurono kernel lock order

The rule: a cpu may take a lock only if every lock it already holds sits ABOVE it in this list.
`kurono.lockcheck=1` checks the order at runtime (`[lockchk]` lines) for the registered locks.

```
 1. kls_lock                      big syscall lock (linux_syscall.cpp kls_lock / KlsGuard)
 1c. g_gui_lock (gui)             compositor state (ui/gui_lock.cpp): the wayland per-surface shadows,
                                  the wm window list, the desktop/taskbar state and the graphics damage
                                  list. serialises the gui kproc's frame composite against the cross-cpu
                                  writers of exactly that state: the wayland client requests (on_data,
                                  run from the client's send() on any cpu), DispatchPendingFrames,
                                  PollClientLiveness, Forward{Key,Pointer*}, InputManager::Poll (input
                                  kproc) and KuronoShell::PumpUI. owner word = cpu + 1 (the same encoding
                                  kls uses), recursive per cpu, IF left as the caller had it.
                                  p1-kp-gui Phase 2 (kurono.kls.gui=global reverts, as does kls=global):
                                  the render block (Graphics::GuiFrameEnter .. GuiFrameLeave) used to
                                  hold kls for its whole composite (~87% of the gui's kls hold time on an
                                  idle devtest, ~374 ms of ~428 ms per 10 s). it now DROPS kls and holds
                                  gui + g_fb_lock; every writer above takes gui under kls. gui -> fb/mb/
                                  fcb/clip/vfs/kpty/heap is the legal direction (all rank below 2); the
                                  render never re-takes kls (its whole call tree is kls-free, audited and
                                  lockcheck-proven: no [lockchk] order line with the split on). on_data
                                  holds kls -> gui and a writer that waits on gui during a render holds
                                  kls for the render, which is the exact convoy kls already had - the
                                  render just no longer IS the kls holder. lockcheck: RANK_GUI (2).
                                  Phase 2b (kurono.kls.guibody=global reverts, as do kls.gui=global and
                                  kls=global): the frame BODY between the composite and the pacer wait
                                  (resolution sync, the settings poll, de-update, the task-manager
                                  census, ticks, the damage gate) also drops kls and holds gui. it
                                  reads/writes the same desktop/taskbar/wm/damage state the render
                                  does, so gui does the job kls did for exactly that state; the body's
                                  call tree never takes kls (setup frames keep kls: their Prepare and
                                  job handlers need it). before this the body's once-per-iteration kls
                                  take was ~98% of the idle desktop's kls acquires (firefox 300 s: acq
                                  305k -> 37k, hold 1337 -> 154 ms on the same kernel, the gui body and
                                  render both 0 in [guiph]). the pacer wait and the idle sleeps still
                                  release gui first, exactly as they released kls.
 1b. ext4 writer token (ext4tok) Ext4::WriterBegin/End (ext4.cpp, p1b-ext4-write): one per fs, recursive per
                                  task. it is the serializer only in the rollback mode `kurono.ext4.mc=global`
                                  (and still quiesces Mount/Unmount); the default mode uses the 5c0-5g object
                                  locks below. in token mode it is held across the device I/O of every ext4
                                  metadata/data mutator. taken with kls or nothing held (never under proc/mm/
                                  5b/6b or any spinlock), and a holder never takes kls or yields; a waiter
                                  pause-spins (TLB service when IF-off).
                                  inside it: E4MetaWr (namespace seqcount), then 5b, then 6b. lockcheck: RANK_PROC
 2. proc_lock          (phase 1)  process table: slot claim + publish, wait4/exit handshake, vfork links.
                                  never nested with mm_lock: take mm outside proc sections
 3. mm_lock            (phase 1)  per address space: 64 static stripes keyed by the AS root (kurono.mm.stripes=16
                                  = the 16 it had from 2026-11-15 to 2026-12-25) (ls_mm.cpp
                                  mm_lock_as); reentrant per cpu; replaces g_mmap_lock; never two stripes nested
                                  execve's teardown of the old image runs under the old AS's stripe alone,
                                  after sys_execve released kls (ExecRetire; kurono.kls.execretire=global
                                  keeps it inside the kls hold), like the reap path's destroy_as_serialized
                                  execve also drops kls for its argv/envp copy-in and image buffer allocation
                                  (kurono.kls.execargs=global keeps them held, the mm revert too): the reads
                                  take the caller's stripe, then exec_record_alive under proc_lock.
                                  p1s-execpre (kurono.kls.execpre=global reverts, as do kls.exec=global and
                                  kls=global): the PROLOGUE - ResolvePath + the shebang/ELF magic probe
                                  (KVFS::ReadFile) - also runs between two kls windows, after the entry
                                  elided kls and before ExecKls re-takes it, when the path is a plain
                                  absolute one (not relative, not /proc, not /dev, not a firmware dir) and
                                  no ext4 volume is mounted. it reads no record field for those paths
                                  (ResolvePath's record derefs are exactly the /proc, relative and fd
                                  shapes the gate excludes) and KVFS::ReadFile takes g_vfs_lock (6) and
                                  its lazy read runs the nvme read off kls already, so the global
                                  serializer bought nothing and a lazy binary's two header reads
                                  (up to a disk latency each) ran holding it, stalling every cpu. an
                                  ext4 mount keeps the prologue under kls (its path walk relies on it
                                  in token mode). the record is revalidated after the window (a SIGKILL +
                                  wait4 can reap it, a fork republish the slot: exec_record_alive under
                                  proc_lock) before the body publishes into it. [klsphase] pre= measured
                                  ~348 us of the ~486 us hold per exec in kurono.churn; it is now 0.
 4. g_rext_lock, g_shm_lock, g_fq_lock (frame quarantine), g_hole_lock (mmap hole cache)
                                  g_shm_lock (RANK_SHM) is the memfd family's own lock off kls
                                  (kurono.kls.memfd=global reverts): slot claim, the size/base commit
                                  of ftruncate/fallocate, the release, and a memfd mmap's frame borrow
                                  (taken under that AS's mm stripe). an elided body commits only while
                                  shm_fd_names() says its fd still names the slot, checked under it.
                                  never across an allocation of the backing or a user copy.
    g_net_lock (p1c-net, RANK_NET)  the bridge's TCPStack mutation lock (linux_netbridge.cpp):
                                   every mutating TCPStack call plus the NetworkProcess drain.
                                   Measured nesting (kurono.lockcheck=1): net -> vfs (a tcp event
                                   calls RuntimeLog::LogNetwork, which appends the log through
                                   KVFS), net -> alarm and net -> sched (the tick preempts with IF
                                   on and posts alarms / schedules). So net sits ABOVE vfs, alarm
                                   and sched and BELOW mm/proc; TCPStack itself takes no lock and
                                   the heap/PMM under it rank below. Held with IF ON (an ISR may
                                   land inside it), never across a wait: the bridge is strictly
                                   non-blocking, and a blocking connect is emulated in the syscall
                                   layer, which parks only with net released. Readiness/rx-count
                                   are plain single-word reads (bounded staleness).
                                   socket() claims a bridge slot, takes a TCPStack socket and
                                   publishes the slot in ONE g_net_lock section (AllocSocket scans
                                   for the first free slot; outside it two cpus picked the same
                                   slot, the second memset a live socket). the rank sits above
                                   heap/PMM so the allocation that section does is the legal
                                   direction.
                                   loopback (linux_loopback.cpp): the port table, accept queues and
                                   datagram queues are under it too. UnixSocket calls (the stream
                                   ends) and poll wakeups are made after it is released. the
                                   process exit sweeps close inet sockets under kls, like close(2).
 5. fd table header lock -> g_fd_rsv_lock -> g_fd_grave_lock
                                  g_ofile_lock (the ids of open files, for epoll watches) is a leaf below the
                                  fd table lock: ofile_share under it, ofile_reserve (allocates) before it.
                                  the last ofile_release takes the lk of each epoll that watches the file, one
                                  after the other and never with g_ofile_lock held; no path takes an fd table
                                  lock under an epoll's lk.
                                  the elided close(3) (p1c-close; kurono.kls.close=global
                                  reverts, and kurono.kls.memfd=global also reverts the memfd
                                  part) takes the slot out of the table under this lock (open
                                  = false) and then DROPS it before the release: g_shm_lock is
                                  level 4, ABOVE the fd lock, so shm_maybe_release (a memfd
                                  close) must not run inside an fd-lock section - the same
                                  reason dup's memfd path takes no g_shm_lock. any type other
                                  than socket/pipe/memfd found in the snapshot still finishes
                                  under kls in sys_close.
                                  the /proc/self/fd/N clone (firefox's DupReadOnly) snapshots
                                  its source under this lock, the sys_close/dup pattern. for a
                                  memfd it also publishes the clone (snapshot, shared-shm
                                  reference, open = true) in that ONE section: a sibling elided
                                  close clears `open` under the same lock before its release
                                  scan (shm_slot_referenced), so the scan either sees the clone
                                  or the clone sees the source already closed - never a clone
                                  naming a freed or recycled shm slot. every other REFCOUNTED
                                  type (ext4 handle, unix socket/pipe sd, inet bridge slot, pty
                                  pair, drm file) takes its backend reference in that same
                                  section too (lsx::retain_dup_backend, the fd_dup_locked rule):
                                  the source close clears `open` under this lock before its
                                  release, so the backend can no longer be freed or recycled
                                  under the clone. a KVFS clone reopens its cursor by the
                                  snapshotted path OUTSIDE the lock (KVFS::Open takes
                                  g_vfs_lock, level 6) and must NOT take an alias on the source
                                  handle. KNOWN residual: epoll/eventfd/timerfd/signalfd name
                                  non-refcounted global slots, so a clone of one still shares
                                  the slot with the source (fork stubs those backends to -1);
                                  no caller clones one today.
                                   p1g-close2 (kurono.kls.close2=global reverts, as do
                                   kurono.kls.close=global, kurono.kls.fs=global and
                                   kurono.kls=global) also closes a kvfs or state-free fd off
                                   kls. the slot is already out of the table under this lock
                                   before the release runs; after that the release chain does
                                   NOTHING for CONSOLE/DEVNULL/DEVURANDOM/PROC/URING/LANDLOCK/
                                   FANOTIFY/SIGNALFD (kls covered nothing there), and for KVFS
                                   only kvfs_release (an atomic alias count, then KVFS::Close
                                   under g_vfs_lock 6) + flock_drop (g_flock_lock 7) - both
                                   already run off kls on this tree (the kvfs mmap pin release
                                   goes through kvfs_release; getpid calls region_owner off kls).
                                   a close whose snapshot type changed to something else still
                                   takes kls in the body. PTY (pair refcounts the terminal
                                   render reads) is NOT covered.
                                    p1s-ext4close (kurono.kls.ext4close=global reverts, as do
                                    kls.close2=global, kls.close=global, kls.fs=global, kls=global)
                                    also closes an EXT4 fd off kls: 251k close(3) calls held kls
                                    861 ms (max 2810 us each) on the ext4 stress image, the whole
                                    device-rights at boot. the body's release is
                                    ext4_release_gen -> Ext4::CloseGen, which takes only ext4's
                                    own locks - g_ext4_fd_lock (5b) to clear the slot, ic_release
                                    (again 5b) to drop the icache ref, and, only when this was
                                    the last fd of an unlinked inode, ReapInode OUTSIDE the fd
                                    lock under E4JbdTx / E4INODE / E4GROUP / E4SW / E4META (all
                                    5c0-6b). that is exactly the shape the kls-free ext4 read
                                    (p1b-ext4-read, rd_fd) already relies on, and ReapInode's own
                                    header says it runs from a reader's unpin with no
                                    transaction open. kls had been the serializer only because
                                    close was never attempted. a sibling close+reopen of the SAME
                                    fd slot between the fd-table snapshot and the release is
                                    handled by the gen check: CloseGen answers EBADF when
                                    open_files[fd].gen no longer matches the LinuxFd.bgen the
                                    slot recorded at open (the same rule rd_fd applies on the
                                    read side), so a stale close never ends the NEW
                                    description. the alias count (g_ext4_extra, bumped by
                                    fork/dup) is still shared, so a non-last alias only
                                    decrements. [klsfd] close t2= disappeared from the top-12
                                    with this on, and EXT4TEST/KSELFTEST stayed PASS, 0 lockchk
                                    order.
 5b. g_ext4_fd_lock                ext4 open_files[] fd slots (ext4.cpp); sits BEFORE g_vfs_lock and
                                    is held while a slot is copied in/out or the mounted state is
                                    published, never across a device read/write, never nested with
                                    g_ext4_lock (6b)
 6. g_vfs_lock                    kvfs
                                    the kls-free file mmap (kurono.kls.kvfsmap=global reverts) reads a resident
                                    kvfs file through KVFS::ReadHandleAt: one g_vfs_lock hold per page, taken under
                                    the mm stripe, on a handle pinned by an alias count (kvfs_pin, under the fd
                                    lock with no vfs lock nested) and checked against the node HandleInfo named.
                                    p1s-kvfsmaplazy (kurono.kls.kvfsmaplazy=global reverts, as do kls.kvfsmap=global,
                                    kls.fs=global, kls=global): the same for a LAZY kvfs file, i.e. the .so/libxul
                                    load path. the elided body reads the file 256 kb at a time through
                                    KVFS::ReadHandleAt under g_vfs_lock, inline under the mm stripe, with no raw
                                    KVFSNode* outliving the lock and no mmap_prefetch read-ahead (prefetch skips
                                    an elided caller). on a firefox start mmap(9) was 569 calls / 304 ms of the
                                    ~1657 ms kls hold, #2 after the gui kproc; the cost is that the disk reads
                                    no longer drop kls (they never held it here) but they DO hold the mm stripe,
                                    where kls held nothing below it - a same-AS sibling waits instead of running
                                    against a kls-holding reader.
                                   p1e-kvfsio (read 0, readv 19, write 1, writev 20 of a kvfs file fd;
                                   kurono.kls.kvfsio=global reverts, as do kurono.kls.fs=global and
                                   kurono.kls=global) runs them off kls. read goes through
                                   kvfs_read_user_nokls: a kernel bounce (4 MB), one g_vfs_lock piece
                                   per KVFS::Read, then the copy out under MmUserScope (level 3) -
                                   the shape read_lazy_unlocked already used when it dropped kls for
                                   the whole nvme read, so the block driver does not need kls either.
                                   write is the unchanged KVFS::Write user path: the copy in under
                                   MmUserScope, then g_vfs_lock per 32 KB piece. a section is a
                                   memcpy, a counter or that device wait; kls is never taken inside
                                   one (that would invert). a device node (dev_read/dev_write) and a
                                   closed handle keep kls (KVFS::FdIsDevice, the PRead "devices keep
                                   kls" rule), and an approval-gated write re-takes kls for the
                                   prompt before KVFS::Write. the fd slot and the kvfs cursor are
                                   per-process state: what is left is a lost-fd race (a sibling
                                   elided close, a dup2 or a recycled kvfs handle), the class the
                                   elided kvfs lseek already accepts - no memory unsafety and no
                                   cross-process effect.
                                   p1f-kvfsopen (read-only open(2)/openat(AT_FDCWD) of a kvfs file or
                                   dir; kurono.kls.kvfsopen=global reverts, as do kurono.kls.fs=global
                                   and kurono.kls=global) answers in sys_open without kls. the path is
                                   copied once (the gate's copy) and that copy is judged; a kvfs hit runs
                                   ResolvePath, KVFS::StatInfo and KVFS::Open under g_vfs_lock (6) and
                                   then AllocFd under the fd table lock (5) - each lock taken and
                                   released on its own (the vfs lock is NOT held when the fd lock is
                                   taken), no user memory inside either. anything that is not a clean
                                   kvfs FILE/DIR/MOUNTPOINT hit - /dev, /proc, the firmware dirs, a
                                   write/create/truncate, a symlink it does not name - takes kls late
                                   and runs the old body from the top, exactly like p1b-ext4-meta. no
                                   other process's or mm state is touched.
 6b. g_ext4_lock       (RANK_EXT4)  ext4 fs-metadata lock (ext4.cpp): the shared inode entries' content, i.e.
                                   the inode copy + gen a lock-dropped reader snapshots (read/pread off kls,
                                   kurono.kls.ext4rd=global) and the writer's publish of its working copy.
                                   Sections are a memcpy and a counter: never a device read/write (the nvme
                                   completion wait is a long busy spin under its own queue lock), never a user
                                   copy, never a wait. Sits AFTER g_vfs_lock and before g_futex_lock. 5b may be
                                   held OUTSIDE it (the write publish takes 5b then 6b); 6b is never held while
                                   5b is taken. Writes still run under kls, and take 6b only for the snapshot of
                                   their working copy and the publish.
                                   p1b-ext4-meta: 6b also guards the namespace seqlock's depth counter (E4MetaWr in
                                   every create/mkdir/unlink/rmdir/deferred inode free); the lock-free path walks
                                   (Ext4::StatPathFast/ListDirFast/OpenFast) take NO lock, read the seqlock before
                                   and after, retry, and answer "busy" so the caller redoes the call under kls.
 7. g_flock_lock, g_pollreg_lock, g_sig_lock, g_sigalt_lock, g_alarm_lock, g_sleep_wait_lock,
    g_conn_wait_lock, g_wait_clock_lock, g_ptimer_lock   (leaf-ish syscall side tables; never nest two of them;
                                   g_ptimer_lock is also taken from the tick: posix timers, ls_sig.cpp)
    rt_sigsuspend (130) runs off kls (kurono.kls.sigsus=global reverts, as do sig=global,
    sig2=global and kls=global): it writes only the CALLER's own sig_blocked (a per-thread word,
    the same one rt_sigprocmask 14 already writes off kls), stashes the real mask in the per-slot
    g_ss_* table that only this thread's slot touches, and parks through poll_try_deschedule
    (rt_sigtimedwait 128's restart-then-repoll machinery). unlike 128 it does NOT register in the
    poll table, so there is no waker by task: a remote signal sets this thread's sig_pending
    atomically and the park sees it on its next repoll tick (2 ticks; sigsuspend is a loop in
    every real caller, busybox ash's `wait` included) or at the syscall boundary. it takes no
    other lock, touches no other process, no mm and no shared table. delivery at the syscall exit
    is the elided path's normal pending-signal kls rescue, and that is also what puts the stashed
    mask back. sched=2 only, like the kill family that posts the signals it waits for.
    the per-thread / no-op syscalls run off kls too (kurono.kls.trivial=global reverts them,
    with the rest of that group): arch_prctl (158) writes only the caller's own
    task fs_base/gs_base and this cpu's MSRs (its two GET forms copy out through UAccess), and
    set_robust_list (273), rseq (334) and readahead (187) are accept-and-ignore stubs that
    touch no state at all.
    the rlimit family (p1c-rlim; kurono.kls.rlim=global reverts): getrlimit (97), setrlimit
    (160) and prlimit64 (302) run off kls. the handler answers every resource from
    compile-time constants (the fixed kurono limits: RLIMIT_STACK=8MB, RLIMIT_NOFILE=256, else
    the generous defaults) into a KERNEL buffer and copies it out through UAccess::CopyToUser,
    so it writes only the CALLER's own buffer and no other process, mm state or shared table is
    touched. it takes no lock of its own, so kls is not what makes it safe. (before this it
    raw-stored 16 bytes through the user pointer with no gate - a bad-pointer kernel write:
    prlimit64/getrlimit naming a PROT_READ or kernel page had the store land. the CopyToUser
    move fixes that hole independently of the elision.)
    clock_gettime (228; kurono.kls.clock=global reverts) runs off kls: its monotonic floor is an atomic
    maximum, the rest is the caller's own buffer under its own mm stripe. it keeps kls when the mm
    locks are reverted.
    prctl (157; kurono.kls.prctl=global reverts) runs off kls too. PR_SET_NAME writes only the
    CALLER's own LinuxProcess name and its matching scheduler task name; PR_GET_NAME copies the
    caller's own name out through UAccess; every other op returns 0 without touching state. no
    other process, no mm state and no shared table is touched and it takes no lock of its own.
    the body resolves its record from Scheduler::GetCurrentProcess() (find_process_index_by_task),
    NOT from the per-cpu linux index, because an elided entry skips the clone-built-record resync.
    both name buffers are memset when the record is claimed and never written past the terminator,
    so a concurrent diagnostics reader (%s on task->name / p->name) sees a stale but always
    terminated name - the same window the old kls body had. both user copies used to be raw: SET
    read the string to its NUL with no bound and no access check (a kernel address was read as
    the thread name), GET wrote byte by byte through the user pointer (a PROT_READ page took the
    store). both now go through UAccess, and a failed SET leaves the old name in place.
    rt_sigreturn (15; kurono.kls.sigret=global reverts, as do sig=global, sig2=global and
    kls=global) runs off kls too, sched=2 only like the rest of the family. it restores the
    CALLER's own interrupted context from the sigframe its delivery wrote on its own user stack
    and rewrites this cpu's syscall frame: the frame read takes the caller's own AS stripe
    (sig_read_user, level 3), the mask restored is the caller's own sig_blocked word (the same one
    rt_sigprocmask 14 already writes off kls), and the alternate-stack restore goes through
    sigalt_set under g_sigalt_lock (level 7). no other process, no mm state, no shared table is
    read or written. the only thing kls used to add was serialization against signal DELIVERY, and
    that is unchanged: delivery still runs at the syscall exit boundary, which takes kls for a
    pending signal on the elided path (the same rescue rt_sigsuspend relies on). the body resolves
    the caller's record from Scheduler::GetCurrentProcess() + find_process_index_by_task (NOT the
    per-cpu linux index, which an elided entry leaves stale - see the prctl note above) and passes
    it to sig_force_segv for the bad-frame SIGSEGV.
 7b. net (p1c-net; kurono.kls.net=global reverts): the unix socket layer's own locks.
    g_glock, s.lk unix_socket.cpp: the global socket-table lock and one lock per unix socket
                   (g_glock -> s.lk when a socket is created / a pair is locked; a syscall takes
                   one or the other after pinning the socket id under the fd table lock). Both
                   are SpinLockGuard (IF off) and take nothing, so they sit at the leaf tier;
                   not order-tracked (the per-socket locks live inside a static table, like the
                   heap/PMM guards). The tcp side's lock is g_net_lock at level 4.
    The lifecycle (socket, bind, listen, accept/accept4, connect, shutdown, getsockname,
    getpeername, setsockopt, getsockopt) runs off kls: the fd table lock (level 5) only
    re-checks/pins the fd, the socket id is refcounted (LinuxNetBridge::Retain /
    UnixSocket::Retain), and user memory is copied through UAccess + MmUserScope (level 3)
    or a kernel bounce, never under g_net_lock or a socket lock. A slot that is not a socket
    any more when the body runs takes kls there (KlsRescue), like sys_lseek and ioctl.
    The AF_INET bodies pin the bridge slot the way the elided send/recv do
    (fd_get_inet under the fd lock + InetGuard, dropped by inet_put, which takes kls only
    for the rare last-reference teardown): the raw fds[fd].backend_fd is never handed to a
    bridge call now that close(2) of an inet fd runs off kls. The blocking connect pins for
    its own bridge call and in-flight arm, then the wait loop re-pins per entry like the
    elided read path, so no reference is held across the park.
 7c. pty (p1h-ptyio; kurono.kls.ptyio=global reverts, as do kls.pty=global and kls=global):
    read(0) and write(1) of a pty SLAVE run off kls. the pair's own lock (kpty.cpp,
    registered RANK_SIG = level 7) guards every field the body touches; the user bytes go
    through the existing 1 KB kernel bounce and are copied in/out under the caller's AS
    stripe (level 3) with no pair lock held, so no faultable access happens under the irq-off
    lock. the job-control walk (tty_check_change) takes g_proc_lock (level 2) for its
    pgrp/session reads and kls only for the rare SignalGroup post, the same as the elided pty
    ioctl (p1-proc-exec) that already runs off kls. Kpty::SlaveRead/SlaveWrite themselves
    touch only the pair lock and post no signal; SlaveWrite's wake is a poll wake (PtyWake).
    the MASTER side keeps kls: a master write's line discipline (Kpty::MasterWrite -> in_proc)
    can raise SIGINT/SIGQUIT/SIGTSTP through LinuxSyscall::SignalGroup, one of the kls-held
    fan-out walkers (p1-sig-map), and a master read's slave-gone hangup path is the same
    shape. readv/writev (19/20) and the LFD_CONSOLE path keep kls too.
    what kls had been adding was excluding a close of the same fd, which drops the pair
    refcounts and can Free/recycle the pair slot. the elided body therefore pins the pair
    fget-style: pty_*_nokls/PtyIoRef::hold take the fd table lock (level 5), re-check that the
    slot is still the same pty SLAVE (type AND backend_fd) and take a Kpty::SlaveRef - the
    pty_ioctl_nokls pattern, so pair slot reuse mid-body cannot happen. the pin is dropped by
    the wrapper on every return, and explicitly BEFORE every park: a park abandons the kernel
    stack (the syscall restarts from the saved user frame), so a reference held across it
    would leak and keep the pair alive for good; the restarted syscall re-pins from the top.
    if the park falls back in place, hold() re-takes it and answers EBADF when the fd is gone
    or was reused. a slave ref drop is lock-free (it only wakes a master reader).
 7d. state-free write sinks (p1i-wstub; kurono.kls.wstub=global reverts, as does kls=global):
    write(1) (not writev 20) to LFD_DEVNULL, LFD_DEVURANDOM and LFD_SIGNALFD runs off kls.
    the body returns count and touches no process, mm or shared table; the only side effect
    is the /dev/kmsg sink (seals == "KMSG"), which logs one line through SerialLogger (its
    own lock) after copying the user line under the caller's AS stripe (level 3, race 9).
    kls serialized nothing here; readv/writev keep kls.
 7e. readlink / readlinkat (p1p-readlink; kurono.kls.readlink=global reverts, as do
    kurono.kls.fs=global and kls=global): readlink(89)/readlinkat(267) of an ABSOLUTE
    user path outside the excluded prefixes (/proc, /dev, the firmware dirs) run off
    kls. the gate copies the path once (fs_path_copy_ok) and the body copies it again
    into its own frame before deciding, so the string a sibling thread rewrites cannot
    race the decision or the resolve, and an unmapped pointer is EFAULT rather than a
    ring-0 fault. a dirfd-relative readlinkat is rewritten by the x64 entry into a
    kernel stack path and stays under kls (the gate sees the rewritten, relative-free
    path only when the rewrite happened; the body's own copy of a kernel path fails
    StrNCopyFromUser and falls back to the old kls body).
    what it reads: KVFS::StatInfo (g_vfs_lock, level 6) copies the node type and the
    link target OUT under the lock, so the body never holds a raw KVFSNode* past the
    lock - that was a real use-after-free, because a concurrent unlink/rmdir (or the
    last elided kvfs close of an unlinked file, p1g-close2) frees the node and kls no
    longer excludes those bodies. the user destination goes through
    user_dst_writable + MmUserScope (level 3) exactly as before (race 9: an elided
    munmap can still remove the buffer, so the AS stripe is held across the copy).
    no other process, no mm state, no shared table is read or written, and the body
    takes no lock of its own that kls was standing in for. the one remaining call in
    the body that LOOKS shared, blkdev_path_exists (the not-a-symlink answer), returns
    false before touching the block registry for anything that is not under /dev or
    /system/dev - and those prefixes are exactly what the gate excludes, so an elided
    call never reaches blkfd_open_name.
 7f. stat/lstat/newfstatat of a kvfs path (p1q-statnode; NOT a new elision - the gate
    p1b-ext4-meta/step-2b already runs these off kls): gather_stat_path's kvfs branch
    used to do `KVFSNode* n = KVFS::Resolve*` and then read n->perms/type/size/... AFTER
    the resolve returned - the SAME use-after-free 7e fixes for readlink, and live for
    the same reason: p1g-close2 makes the kvfs close that FreeNode()s an unlinked
    node's last fd run without kls. this is reached by the i386/int-0x80 stat path
    (LSYS_STAT) too, and although the int-0x80 gate holds kls, kls no longer excludes
    the elided close, so kls was NOT covering it. fixed by copying the metadata OUT
    under g_vfs_lock (KVFS::StatInfo, level 6) and filling the neutral KStatInfo from
    that by-value copy (fs_si_to_info) - the identical primitive and field mapping the
    elided stat path (fs_stat_fast) already uses for a kvfs hit, so the values are
    byte-for-byte the same. no node pointer survives the lock; the /kurono/ overlay
    re-resolve is the same call with nofollow=false. worst residual is the accepted
    lost-node window 7e already documents (the link/file can change between resolve and
    answer, which POSIX leaves unspecified).
 7g. statx (332) (p1r-statx; kurono.kls.statx=global reverts, as do kurono.kls.fs=global
    and kurono.kls=global): statx runs off kls on the same shape as 7f's stat family.
    the body (LinuxSyscall::sys_statx, ls_fs.cpp) is the stat64 family's: on the elided
    path the private path copy, ResolvePath, KVFS::StatInfo under g_vfs_lock (6) and
    the ext4 StatPathFast fallback - no KVFSNode* survives either lock, so the raw-node
    read is gone (the same use-after-free 7e/7f closed). AT_EMPTY_PATH is the fstat leg
    (fs_statx_by_fd: KVFS::StatInfoByFd under 6 / Ext4::StatByFd under 5b). the fd
    leg re-decides the type exactly as sys_fstat64 does: a kvfs fd answers from its
    handle (6) or recorded dir path (the gate's AT_EMPTY_PATH arm mirrors fstat's
    case 5 and admits LFD_KVFS), the constant char-dev set
    answers from fs_fstat_const_info (one source shared with fstat, so a console or
    /dev/(u)random fd cannot fall into a /dev path lookup), and any other type takes
    kls late before gather_stat_path - which reads blkfd/proc, the kls-only state the
    path gate already excludes. a path that
    is special, busy or a fault takes kls late through FsKlsGuard and runs the old
    gather_stat_path, so the elided and kls legs report identical values.
    the user block goes out through stat_buf_writable + UAccess::CopyToUser (race 9
    included), so it was the ungated `((uint8_t*)sbuf)[i] = 0` store loop the old
    i386-only handler had that is gone. it was NEVER in the gate before, ran under kls,
    and asked only KVFS (an ext4 path answered ENOENT while stat found it).
    no other process, no mm state and no shared table beyond the metadata copy is read.
 8. g_futex_lock
 9. g_sched_lock -> g_tree_lock   (scheduler.cpp)
10. g_reap_lock, g_free_later_lock
11. PMM (PmmIrqGuard), heap lock, cgroup g_lock, kmemx g_lock
12. TLB broadcast lock            (BroadcastTlbFlush; needs IF=1 on the peers)
```

### ext4 object locks (multicore, steps a-c)

In the default mode the ext4 token (1b) is not the serializer. The driver takes these sleeping
owner-word locks instead (`E4ObjLock`, one per object, pause-spin waiter, recursive per task).
`kurono.ext4.mc=global` collapses every one of them back into the token. It is the A/B and
rollback mode (`tools/ext4host/diff.sh`). They rank between 5b and 6b:

```
 5c0 E4NS      namespace structure: rmdir/rename exclusive, create/mkdir/unlink shared
 5c  E4DIR     one directory's entry array (its own 64-slot stripe array)
 5d  E4INODE   one inode's size/extent tree/link count (64-slot stripe array)
 5e  E4GROUP   one block group's bitmaps + descriptor (array sized at mount)
 5f  E4SW      superblock counters + WriteSb
 5g  E4META    sub-sector metadata read-modify-write (innermost)
```

Order: `E4NS -> E4DIR -> E4INODE -> E4GROUP -> E4SW -> E4META`. The only
equal-rank nesting is two `E4DIR` locks in `rename`, ordered by stripe SLOT (the
array is striped, so inode-number order is not a total order on the locks). A
sleeping-lock holder takes the 5b/6b spinlocks only for the publish after the
mutation; no spinlock is held across device I/O. These owner words are not
registered with lockcheck yet (the arrays are large); lockcheck still covers
the token, 5b and 6b. Details: `src/linux/ext4/DESIGN-multicore.md`.

## Rules
1. **Nothing below kls takes kls.** A path that holds mm_lock (or anything lower) must not call into
   code that does `KlsGuard`/`kls_lock()`. Code that needs both takes kls first.
2. **The page-fault path only try-locks mm_lock.** If the try fails, it drops everything, waits with
   IF on (pause loop, bounded like kls's `sti` wait) and retries the whole fault. Faults never spin on
   mm_lock with IF off, because the holder may be waiting for this cpu's TLB-shootdown ack.
3. **TLB broadcasts happen after the page-table lock is dropped where possible.** Collect the range
   under mm_lock, unlock, then flush. Frames freed by munmap/madvise go to the quarantine and are freed
   only after the flush epoch passes (the existing `g_fq_*` proof), never directly.
4. **No blocking under a spinlock.** Scheduler block/sleep/yield and futex wait are called with no
   spinlock held except kls (kls is released around blocking by `KlsGuard`'s drop paths). IF must be on.
4b. **An IF-off waiter must service a pending TLB round.** A cpu that spins on mm (or kls) with
   IF off cannot take the broadcast IPI, so the broadcaster would wait for an ack that never
   comes and continue with the flush unproven. Such waits call
   `SMP::ServicePendingTlbInline()` while they spin (sched=2; the old mode keeps the shared
   ack counter). The fork demotion flush runs inside the parent mm span (see rule 3: the
   demotion->flush gap is the stale-writable window); this rule is what keeps that proof.
4c. **Nobody waits for anything slow under mm.** A kls holder may be spinning on that stripe (kls -> mm
   is the legal order), and then every syscall of the machine waits too. So no prompt, no sleep, no kls,
   no network and no file read between mm_lock_as and mm_unlock_as: copy the user bytes in a scope of
   their own, close it, then go on. The case that taught it (2026-12-25): the write to /dev/kexec held
   its MmUserScope across AdminGate::Authorize. While the owner read the prompt a driver container took
   kls for clock_gettime and waited for the same stripe; after the answer the writer waited for kls from
   that very cpu. Only the 3 s kls hard steal ended it, once per waiter: freezes of 3 to 16 s.
   `[mmlk] BUG:` names both places when a cpu sleeps or takes kls with a stripe held (always on),
   `[stall]` and `[kls] victim` name the stripe a cpu waits for, its owner and where it was taken,
   `[mmlong]` (kurono.klsprof=1) lists every hold of 20 ms or more.
   File maps read their bytes before the lock (mmap_prefetch, mmap_prefetch_off).
5. **Leaf locks stay leaves.** Level 7 locks never nest with each other; level 11 locks never take
   anything above them; heap allocation under any lock is allowed (heap is level 11), but freeing a
   Process or address space is done through the free-later path, not inline.
6. **kmemx and the futex phys-key walk read user page tables without kls.** Freeing a page table
   (planned: empty tables at munmap) must hold mm_lock AND exclude kmemx (its g_lock) AND be invisible to
   futex_phys_key (walk under mm_lock or a per-mm generation check), then go through TLB flush + quarantine
   before the table frame is reused.
7. **Every move off kls has its own revert flag** (`kurono.kls.<area>=global` style, as in stage 3), so a
   bad change can be turned off on the laptop without a rebuild.
   `exit_group` (231) is elided at entry, and its body's sibling group-kill + leader handshake
   (`struct XgKls`, ls_proc.cpp sys_exit_group) now run off kls too: every structure in that
   scope has its own lock (sched/reap/proc), the destroy is reaped-CAS-claimed, and two
   concurrent exit_group/kill calls funnel through MarkProcessExited + QueueDeferredReap. The
   free-later ring was the named risk, and it was measured NOT to be throttled by this hold:
   `kurono.churn=1` x1000 on -smp 4 gives 720 pending / 0 leaked of 4096 either way, and at the
   old 512 ring (`kurono.freelater=512`) 3095 (off) vs 2878 (on) leaked over the same 1000
   rounds - the ring size leaks, kls never hid it. `kurono.kls.xg=global` (also
   `kurono.kls=global`) restores the old kls hold.
8. **`[lockchk] order: hold tlb(15) then take sched(10)` / `... then take alarm(9)` is expected.** The
   TLB broadcast lock is held with IF ON on purpose (the peers must be able to take the IPI and ack), so
   an IRQ can land inside it. The ISR paths then take locks that rank ABOVE it: the tick's
   `kls_timer_preempt` -> `alarm_sweep` takes alarm, its preempt path takes sched (and the fault path
   takes mm). The checker sees that as an inversion because level 12 is the lowest rank. It is not a
   deadlock cycle: the ack the broadcaster waits for is only ever deferred by an IF-off holder of sched,
   alarm or mm, such a holder never blocks (rule 4) and enables IF again promptly, and the wait is the
   bounded 20 ms one (rule 4b). What would deadlock is a tlb holder waiting for a lock that a cpu
   holding it is itself waiting to take a TLB ack from - no such path exists today.
   Seen on 2026-11-26 with held_at = KernelVMM::CloneAddressSpace's BroadcastTlbFlush and take_at =
   isr_common_handler; the same line had already been reproduced on the base kernel. Do not "fix" it by
   making the TLB lock IF-off (that breaks every shootdown). A useful future change is a lockcheck
   notion of ISR-taken locks, not a rank change.

## Lock IF state today
- kls: waits with IF on; fault bodies run IF off; syscall bodies run IF on.
- `SpinLockCpuGuard` (g_mmap_lock): leaves IF as the caller had it (IF on in syscall context). An irq
  or exception path must never take the same lock. Check each lock's guard type before nesting it.
- `SpinLockGuard`/`LockIrqSave`: IF off. Never take a lower IF-on lock (one that may wait for an IPI
  ack) while holding one of these.

## Run bits (proc/scheduler.cpp, `kurono.runbits=0` turns them off)

The pickers do not walk the list of all tasks. Every task in the list has a place in `g_rt_tab`
(`Process::run_ix` = place + 1) and two bits:

| bit | true when | read by |
| --- | --- | --- |
| `g_rt_run` | state is Ready or Running | `ClaimReadyThreadForCpu`, `pick_next_user_nolock` |
| `g_rt_sleep` | `sleep_ticks` is not 0 | `PromoteDeferredWakes`, `OnTimerTick` |

`g_rt_as[place]` holds the page tables of the task, for `FindStackOwnerInRange`, `PageIsLiveStack` and
`TidWords`.

- **Who sets a bit.** Whoever makes the condition true sets the bit right after the store, with
  or without a lock. `state = x` and `sleep_ticks = n` do it themselves (`RunState`,
  `SleepTicks`). A compare and swap on the state skips them, so `Scheduler::RunMark` follows it:
  `SetLiveState`, `LoadUserFrame`, `ScheduleNextUser` (a refused load), `wake_blocked_to_ready`,
  `wake_blocked_claim`, `wake_publish_ready`, `ap_dispatch_reenter` (a load that failed). Setting
  a bit is a locked `or`.
- **Who clears a bit.** Only a walk (`TaskWalk::next`) clears it, and a walk holds
  `g_sched_lock`. When the condition is false, the walk clears the bit with a locked `and`, looks
  at the task again, and sets the bit again if the condition is true by now.
- **Why no wake is lost.** The waker does *store state, `or` bit*, and the walk does *`and` bit,
  load state*. Both middle steps are locked operations on the same word, so one comes first. If
  the `or` is last, the bit is set. If the `and` is last, the store before the `or` is already
  visible, and the second look finds Ready and sets the bit.
- **A cpu that goes idle** sets `g_cpu_idle[cpu]` (seq_cst, interrupts off), walks the bits once
  more, and only then halts. The waker does *store state, `or` bit, read `g_cpu_idle`, send the
  ipi*. Either the walk sees the bit or the waker sees the idle flag.
- **A bit too many** costs one look at the task. It is never a wrong pick, because every picker
  still checks state, frame, affinity and on_cpu.
- **Places** are filled and emptied under `g_sched_lock`, in the two functions that link and
  unlink the list. `rt_add` publishes `run_ix` and then sets both bits, so a state set before
  that is not missed. A mark on a task that has just left the list sets the bit of an empty
  place or of another task, which is a bit too many. With more than 2048 tasks the bits are
  switched off and everything walks the list.
- **`g_rt_as`** may name old page tables (a teardown stores 0 past `SpaceRef`), so a walk reads
  the task's own field before it believes it. It is written after that field: a task that just
  got page tables does not run yet.
- **The net.** `CheckRunBits`, from the heartbeat four times a second, walks the whole list. A
  task with a true condition and no bit, seen twice 50 us apart, gets the bit back, a cpu is
  kicked, and the log says `[runbits] REPAIRED`. That line means a store without its mark. There
  is one harmless way to get it: a cpu that stood still for more than 50 us between the two
  looks (an interrupt, or a busy host under a VM). `kurono.runbits=lose` drops one mark in 512,
  to check that the net holds.
