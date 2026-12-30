// linux af_netlink NETLINK_ROUTE replies and interface state for ioctl
#ifndef LS_NETLINK_H
#define LS_NETLINK_H

#include "../kernel/types.h"

struct LinuxFd;

namespace lsnet {
int  Alloc();                              // new socket slot, or -1
void Retain(int slot);
void Release(int slot);
bool Pending(const LinuxFd* f);            // a reply waits to be read
int  Send(LinuxFd* f, const uint8_t* req, int len);   // parse one request
int  Recv(LinuxFd* f, uint8_t* out, int maxlen);      // build queued dump, else -EAGAIN
int  RecvEx(LinuxFd* f, uint8_t* out, int maxlen, bool* truncated, int* full_len, uint32_t flags = 0);

// live interface state shared with sys_ioctl SIOCGIF*
bool        IfPresent(const char* name);
bool        IfIsUp(const char* name);
bool        IfHasIPv4(const char* name);
uint32_t    IfIPv4(const char* name);
uint32_t    IfMask(const char* name);
uint32_t    IfBroadcast(const char* name);
void        IfMAC(const char* name, uint8_t out[6]);
int         IfIndex(const char* name);
const char* IfNameByIndex(int idx);
}

#endif
