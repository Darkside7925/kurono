// fixed tables: what each one holds, and a line when one is full instead of silence.
// kurono.limits=1 prints every table's peak and limit; kurono.limits.old=1 puts the old
// sizes of the grown tables back.
#pragma once
#include <stdint.h>

namespace Limits {

//  X(id, name, limit, limit before it was grown)
#define KLIMITS(X) \
    X(TASKS,        "live tasks",                 1024,   256) \
    X(LPROCS,       "linux processes and threads", 768,   256) \
    X(GROUP,        "threads of one process",      768,   256) \
    X(KPROCS,       "kernel processes",            160,   160) \
    X(FUTEX,        "futex waiters",              1024,   256) \
    X(SLEEP,        "sleep waiters",               768,   256) \
    X(POLLREG,      "parked pollers",              768,   192) \
    X(EPOLL,        "epoll instances",             512,    32) \
    X(EPWATCH,      "fds of one epoll",            192,    64) \
    X(EVENTFD,      "eventfds",                   1024,    64) \
    X(TIMERFD,      "timerfds",                    256,    64) \
    X(KVFS_FDS,     "open files (kvfs)",          4096,  1024) \
    X(ORPHANS,      "deleted files still open",    512,    64) \
    X(INOTIFY,      "inotify instances",           128,    32) \
    X(INOWATCH,     "inotify watches",            4096,   512) \
    X(FILEMAP,      "shared file mappings",        512,   128) \
    X(UICONF,       "settings keys",               256,   128) \
    X(WIFI,         "wifi networks",                96,    16) \
    X(WP_ROOT,      "wallpapers in the KURONO root", 256,  64) \
    X(TASKMGR,      "task manager rows",           256,    64) \
    X(USB_DEV,      "usb devices per controller",   32,    16) \
    X(TERMINALS,    "terminal windows",             16,     8) \
    X(PTY,          "pseudo terminals",             32,    32) \
    X(FIFO,         "named pipes",                  32,    32) \
    X(NETLINK,      "netlink sockets",              32,    32) \
    X(SYSVIPC,      "sysv ipc objects",             64,    64) \
    X(FILELOCK,     "file locks",                  256,   256) \
    X(FLOCK,        "flock locks",                 128,   128) \
    X(ASYNC,        "async io fds",                256,   256) \
    X(PTIMER,       "posix timers",                128,   128) \
    X(E4MAP,        "mapped ext4 files",           512,   512) \
    X(E4FILES,      "open ext4 files",            1024,  1024) \
    X(UNIXSOCK,     "unix sockets",               1024,  1024) \
    X(WINDOWS,      "windows",                     128,   128) \
    X(WLCLIENTS,    "wayland clients",             256,   256) \
    X(WLOBJECTS,    "wayland objects of a client", 512,   512) \
    X(DBUSCLIENTS,  "dbus clients",                 32,    32) \
    X(DBUSNAMES,    "dbus names",                   64,    64) \
    X(HRTIMER,      "hrtimers",                     64,    64) \
    X(BLOCKDEV,     "block devices",                16,    16) \
    X(IOMMUDOM,     "iommu domains",                 8,     8)

enum Id {
#define KLIM_ID(id, name, cap, old) id,
    KLIMITS(KLIM_ID)
#undef KLIM_ID
    ID_COUNT
};

uint32_t Cap(Id id);                  // the limit in use this boot
void Used(Id id, uint32_t n);         // n entries (or highest index + 1) are taken
uint32_t Peak(Id id);                 // the high water mark Used() saw
void Full(Id id);                     // "[full] name, limit N", once per boot
void Tick();                          // report: kurono.limits=1, and hourly past 75 %

}
