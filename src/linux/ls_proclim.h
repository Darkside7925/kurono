// per-process limits, prctl state, parent death, cpu timers, flock and queued
// siginfo for the linux syscall layer
#ifndef LS_PROCLIM_H
#define LS_PROCLIM_H

#include "ls_internal.h"

namespace plim {

struct SigInfo { int32_t code; uint32_t pid, uid; int32_t status; uint64_t utime, stime; };   // times in 1/100 s

// slot lifetime
void slot_init(int slot, int parent_slot, LinuxFd* fds);
int  leader_slot(LinuxProcess* p);          // the record that owns the process-wide state
void exec_reset(Process* task);
int64_t personality(LinuxProcess* p, uint32_t v);
void set_vfork(int slot);                   // a vfork child is its own process until it execs

// limits
int64_t  getrlimit(LinuxProcess* p, uint32_t res, uint64_t uptr);
int64_t  setrlimit(LinuxProcess* p, uint32_t res, uint64_t uptr);
int64_t  prlimit64(LinuxProcess* p, int pid, uint32_t res, uint64_t newp, uint64_t oldp);
bool     nproc_allows(LinuxProcess* p);
int64_t  fsize_allow(LinuxProcess* p, uint64_t offset, uint64_t count);   // bytes allowed, or -EFBIG with SIGXFSZ posted
bool     fsize_limited();
bool     as_allows(LinuxProcess* p, uint64_t add_bytes);

int64_t  prctl(LinuxProcess* p, int op, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, bool* handled);

// parent death and waiting
void proc_death(int slot);                  // once per process: reparent, pdeathsig, cpu totals
bool autoreaps(LinuxProcess* parent);       // SIGCHLD ignored or SA_NOCLDWAIT
void set_reparented(int slot);
bool reparented(int slot);
void set_wait_restart(int slot, bool on);
void wake_restart_waiters(LinuxProcess* parent);

// cpu accounting
void thread_exit_cpu(LinuxProcess* p);
void capture_death(int slot);
void charge_parent(int child_slot);
int  copy_child_rusage(int child_slot, uint64_t uptr);
int64_t getrusage(LinuxProcess* p, int who, uint64_t uptr);
void times(LinuxProcess* p, uint64_t out[4]);
void child_times(int child_slot, uint64_t* utime_100, uint64_t* stime_100);

int64_t setitimer_cpu(LinuxProcess* p, int which, uint64_t newp, uint64_t oldp);
int64_t getitimer_cpu(LinuxProcess* p, int which, uint64_t curp);

// flock:
uint32_t ofd_new();
int      flock_try(LinuxFd* f, bool exclusive);   // 0, -EAGAIN or -ENOLCK
void     flock_unlock(LinuxFd* f);

int64_t  set_robust_list(LinuxProcess* p, uint64_t head, uint64_t len);
int64_t  get_robust_list(LinuxProcess* p, int pid, uint64_t headp, uint64_t lenp);
uint64_t robust_take(int slot);             // the registered head, cleared
void     robust_task_exit(LinuxProcess* p); // linux_syscall.cpp
void     robust_group_exit(Process* any_task);

// queued siginfo for the signals this layer posts
void siginfo_set(LinuxProcess* target, int sig, int code, uint32_t pid, uint32_t uid,
                 int status = 0, uint64_t utime = 0, uint64_t stime = 0);
bool siginfo_take(int slot, int sig, SigInfo* out);
void siginfo_bytes(const SigInfo& si, int sig, uint8_t* info32);   // siginfo_t bytes 0..31

int64_t pidfd_getfd(LinuxProcess* p, int pidfd, int targetfd, uint32_t flags);

}  // namespace plim

#endif  // end
