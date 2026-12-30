#pragma once
#include "types.h"

//  kld camera bridge, broker side: the shared ring to the uvc container.
//  wire format: kld/lx_emul/kimpl/lx_v4l2_proto.h. the linux abi half is
//  src/linux/video_dev.cpp.

struct Process;

namespace KldV4l2 {

bool Attached();

int     FileAlloc(uint32_t node, uint32_t busy);                    // id, or -errno
void    FileClose(uint32_t id);                      // the container releases it behind running requests
bool    FileAlive(uint32_t id);
uint32_t FileEvents(uint32_t id);                    // poll mask from the container
int     NodeCount();
bool    NodeInfo(int n, char* card, int cap);

// one pending request per task; gen keeps a stale release from another task
int      FindByTask(Process* task, uint32_t* gen = nullptr);
bool     SlotIs(int slot, uint32_t op, uint32_t file, uint32_t cmd);
int      Claim(Process* task, uint32_t* gen);        // a free slot, or -EBUSY
uint8_t* Data(int slot);
uint64_t DataUserVa(int slot);                       // the data area as the container sees it
bool     Submit(int slot, uint32_t gen, uint32_t op, uint32_t file, uint32_t node, uint32_t cmd, uint64_t off, uint64_t len);
void     SetExt(int slot, uint32_t gen, uint32_t count, uint64_t uptr);
bool     GetExt(int slot, uint32_t gen, uint32_t* count, uint64_t* uptr);
bool     Ready(uint32_t slot);
int64_t  Result(int slot, uint32_t gen);
void     Release(int slot, uint32_t gen);
void     Abandon(int slot, uint32_t gen);
void     TaskGone(Process* task);
int      MapFrames(int slot, uint32_t gen, uint64_t* frames, uint64_t pages, uint64_t* cva, uint32_t* cgen);
void     CutFrames(uint32_t cgen, uint64_t cva, const uint64_t* frames, uint32_t pages);
void     AsDestroyed(uint64_t as);

int64_t Call(Process* cur, uint32_t op, uint64_t a0, uint64_t a1);
void    ContainerGone(uint64_t as);

}  // namespace KldV4l2
