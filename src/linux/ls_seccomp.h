// seccomp filters and signals raised by the running instruction
#ifndef LS_SECCOMP_H
#define LS_SECCOMP_H

#include "ls_internal.h"

namespace lsx {

extern uint32_t g_seccomp_live;   // threads that carry a filter: 0 costs one load per call
bool    seccomp_on(LinuxProcess* p);   // may p use filters at all
void    seccomp_admit(uint32_t task_pid);     // this program may, and its children (Process::pid)
void    seccomp_slot_init(int slot, int parent_slot);
void    seccomp_slot_free(int slot);
int     seccomp_mode(LinuxProcess* p);
int64_t seccomp_call(LinuxProcess* p, uint32_t op, uint32_t flags, uint64_t uargs);
void    seccomp_kill(Process* task, LinuxProcess* p);   // SIGSYS, default action, at the exit of this call
bool    seccomp_entry(LinuxProcess* p, InterruptFrame* frame, bool* kill);

// a signal the thread caused itself (fault, seccomp trap): goes to its handler
// before the next instruction. false: no handler, blocked, or no stack.
struct SyncSignal { int sig, code, err_no; uint64_t addr, extra, err, trap, cr2; };
bool sig_deliver_sync(InterruptFrame* frame, const SyncSignal& s);

}  // namespace lsx

#endif  // end
