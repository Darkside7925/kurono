// ls_ipc.h - system v shared memory, semaphores and message queues
#ifndef LS_IPC_H
#define LS_IPC_H

#include "linux_syscall.h"

namespace lsx {
// every system v call except shmdt, which needs the munmap in the dispatcher
int64_t sysv_dispatch(uint32_t id, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4);
// shmdt: the length of the attach at addr for the caller, or -EINVAL
int sysv_shmdt_len(uint64_t addr, uint64_t* len);
// a range was unmapped: forget the attaches that started inside it
void sysv_note_unmap(uint64_t as, uint64_t addr, uint64_t len);
// fork copied parent_as: the child holds the same attaches
void sysv_fork(uint64_t parent_as, uint64_t child_as);
// exit and exec: drop dead attaches, apply SEM_UNDO of dead processes
void sysv_sweep();
void sysv_task_gone(Process* task);
// give up the cpu and re-run the current syscall later (poll_deadline_ms bounds
// the nap). 0 = switched away, -EINTR, or the restart value to return
int64_t park_restart(LinuxProcess* p, uint64_t deadline);
// ls_mm.cpp: map a segment's frames into task, returns the address or -errno
int64_t sysv_shm_map(Process* task, int shm_slot_idx, uint64_t addr, uint64_t len, uint32_t prot);
}

#endif
// end of file.
