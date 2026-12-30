// inotify instances and watches (ls_inotify.cpp)
#ifndef LS_INOTIFY_H
#define LS_INOTIFY_H

#include "../kernel/types.h"
#include "../fs/fs_hooks.h"

#define IN_ACCESS        0x00000001u
#define IN_MODIFY        0x00000002u
#define IN_ATTRIB        0x00000004u
#define IN_CLOSE_WRITE   0x00000008u
#define IN_MOVED_FROM    0x00000040u
#define IN_MOVED_TO      0x00000080u
#define IN_CREATE        0x00000100u
#define IN_DELETE        0x00000200u
#define IN_DELETE_SELF   0x00000400u
#define IN_MOVE_SELF     0x00000800u
#define IN_ALL_EVENTS    0x00000FFFu
#define IN_Q_OVERFLOW    0x00004000u
#define IN_IGNORED       0x00008000u
#define IN_ONLYDIR       0x01000000u
#define IN_DONT_FOLLOW   0x02000000u
#define IN_MASK_CREATE   0x10000000u
#define IN_MASK_ADD      0x20000000u
#define IN_ISDIR         0x40000000u
#define IN_ONESHOT       0x80000000u

#define INO_POLL_TYPE    11   // poll registry key type

namespace lsx {
int      ino_alloc();                       // instance slot, or -errno
void     ino_free(int slot);
void     ino_publish(int slot);
void     ino_gc();
int      ino_add_path(int slot, const char* abs_path, uint32_t mask);
int      ino_remove(int slot, int wd);
uint32_t ino_pending(int slot);             // queued bytes
uint32_t ino_seq(int slot);
int      ino_take(int slot, uint8_t* kbuf, uint32_t cap);
}

// reports IN_ATTRIB for path when a metadata syscall leaves its scope
struct InoAttribOnExit {
    const char* path;
    explicit InoAttribOnExit(const char* p) : path(p) {}
    ~InoAttribOnExit() { if (g_ino_watches) lsx::ino_path_event(path, IN_ATTRIB); }
};

#endif  // LS_INOTIFY_H

// end of file.
