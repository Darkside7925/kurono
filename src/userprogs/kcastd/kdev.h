// /dev/kcast for kcastd: the ioctls and events, plus the fake device used before
// the kernel half exists (KCASTD_FAKE=1 or /system/run/kcast/fake).
#ifndef KCASTD_KDEV_H
#define KCASTD_KDEV_H
#include <stdint.h>
#include "ui/kcast_proto.h"

int  kdev_init(void);
void kdev_close(void);
int  kdev_poll_fd(void);
int  kdev_read_event(struct KcastEvent* ev);          // 1 event, 0 none, -1 broken
int  kdev_ask(uint32_t app_pid, uint32_t kinds, uint32_t cursor, uint32_t multiple,
              uint32_t* out_id);
int  kdev_stop(uint32_t id);
int  kdev_handle(uint32_t id);                        // fd or -errno
#endif
