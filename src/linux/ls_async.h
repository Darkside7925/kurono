// signals for ready fds: O_ASYNC, F_SETOWN, F_SETSIG
#ifndef LS_ASYNC_H
#define LS_ASYNC_H

#include "ls_internal.h"

namespace lsx {
uint32_t poll_key_of(LinuxProcess* p, int fd);     // linux_syscall.cpp: the wake key of an fd, 0 = none
bool async_fcntl(LinuxProcess* p, int fd, int cmd, uint64_t arg, int64_t* ret);   // false: not one of these commands
void async_flags(LinuxProcess* p, int fd, uint32_t flags);
void async_closed(const LinuxFd* tab, int fd);     // fd -1: the whole table is given up
void async_event(uint32_t key);
}

#endif  // end
