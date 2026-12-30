// ls_fifo.h - named pipes and mknod
#ifndef LS_FIFO_H
#define LS_FIFO_H

#include "linux_syscall.h"

namespace lsx {
// open() of a fifo. false when resolved is not one. otherwise either *sd >= 0 is
// the pipe end to put in an fd, or *ret is what the syscall returns (an errno,
// or the restart value of a parked open)
bool fifo_open(LinuxProcess* p, const char* resolved, uint32_t flags, int* sd, int64_t* ret);
// mknod(2) of an already resolved path
int64_t do_mknod(LinuxProcess* p, const char* resolved, uint32_t mode);
// a task died while parked in a fifo open
void fifo_task_gone(Process* task);
}

#endif
// end of file.
