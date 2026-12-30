// kld_dri_two.cpp includes this once per server name.
#if !defined(KLD_DRI_H) || defined(KLD_DRI_AGAIN)
#ifndef KLD_DRI_AGAIN
#define KLD_DRI_H
#endif
#include "types.h"

//  KLD drm userspace interface, broker side (stage D5). The Linux ABI half is
//  src/linux/dri_dev.cpp; the wire format is kld/lx_emul/kimpl/lx_dri.h.
//
//  One container (the drm driver) serves /dev/dri for every process. A caller's
//  ioctl/open/mmap becomes a request in one of 32 slots of a shared ring; the
//  caller is parked (restartable, like poll) and a container worker runs the
//  upstream handler. When that handler touches the caller's memory the shim
//  posts a UACCESS op: the PARKED CALLER is woken and does the copy itself,
//  in its own address space, between its memory and the slot's bounce area.
//  The broker never walks another address space.
//
//  end

struct Process;

namespace KldDri {

// request outcomes seen by the caller thread
enum PollResult { POLL_WAIT = 0, POLL_DONE = 1, POLL_UACC = 2 };

struct UaReq {
    uint64_t ptr;
    uint32_t len;
    uint32_t dir;            // LXDRI_UA_*
    uint64_t bounce_phys;    // 4 pages, references held until UaFinish
};

struct Reply {
    int64_t  result;
    uint32_t nseg;
    uint32_t flags;
    uint32_t file;           // the request's file id
    uint32_t exp_cfd, exp_flags;   // a dma-buf the request exported: the container's fd
    struct { uint32_t obj, first, npages, flags; } seg[64];
};

bool Attached();
void SetNoFlush(bool on);   // rig: skip the shootdown broadcast of the object path

// caller side
// files: allocate/free a kernel file id for a minor; DEAD after container death.
int  FileAlloc(uint32_t minor);            // id or -errno
void FileFree(uint32_t id);                // before the open succeeded
void FileClose(uint32_t id);               // after: queues a release behind in-flight requests
bool FileAlive(uint32_t id);
uint32_t FileEvBytes(uint32_t id);
uint32_t FileMinor(uint32_t id);
bool MinorAvailable(uint32_t minor);

// requests. a task has at most one pending request.
int  FindByTask(Process* task);
int  FindBound(Process* task, uint32_t kind, uint32_t file, uint32_t cmd, uint64_t arg, uint64_t mm_off, uint64_t mm_len);
uint32_t ReqFile(int slot);
int  Submit(Process* task, uint64_t as, uint32_t kind, uint32_t file, uint32_t cmd,
            uint64_t arg, uint32_t pid, uint32_t tgid, uint32_t euid, uint32_t egid,
            uint32_t flags, uint64_t mm_off, uint64_t mm_len, uint32_t mm_prot, uint32_t mm_flags,
            uint32_t aux_cfd = 0, uint32_t aux_fd = 0);
bool ReqReady(uint32_t slot);
bool EvReady(uint32_t fid);
int  Poll(int slot, UaReq* ua, Reply* rep);
void UaFinish(int slot, const UaReq* ua, int64_t not_copied);
void Abandon(int slot);
void Release(int slot);
void TaskGone(Process* task);

// container side (broker ops)
int64_t Call(Process* cur, uint32_t op, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3);
void ContainerGone(uint64_t as);
void AsDestroyed(uint64_t as);
bool RangeIsContainerMapping(uint64_t as, uint64_t va, uint64_t len);

// resolves a segment list against live objects. It takes one reference per frame for the
// caller's mapping, and frames[] receives physical addresses.
int  ObjResolve(const Reply* rep, uint64_t max_pages, uint64_t* frames, uint64_t* n, uint64_t* pte_attr);   // pte_attr: pat bits of the objects' caching mode
void FramesRelease(const uint64_t* frames, uint64_t n);

// ids are 16 bit (generation << 8 | slot), small enough for the unix socket control message.
int      DmabufCreate(const Reply* rep, uint32_t cfd, uint32_t* id_out);   // keeps one reference per frame; fdrefs = 1; <0: errno (frames dropped)
void     DmabufRelease(uint32_t cfd);   // drop the container's file for an export the kernel could not use
bool     DmabufRef(uint32_t id);        // one more fd (dup, fork, in flight in a socket); false: stale id
void     DmabufUnref(uint32_t id);      // one fd less; the last one frees the frames and releases the container's file
uint32_t DmabufPages(uint32_t id);      // 0: stale
uint32_t DmabufCfd(uint32_t id);        // container fd for an import, 0 when the container instance that exported it is gone
int      DmabufFrames(uint32_t id, uint64_t first_page, uint64_t n, uint64_t* frames, uint64_t* pte_attr);   // retains one reference per frame for a mapping
uint64_t DmabufFrame(uint32_t id, uint32_t page);   // phys of one page, 0 if stale or out of range. Use it at once, no ref.

// an fd exported by an ioctl that is not a dma-buf. The kernel keeps the container's file alive,
// refcounted per open fd, and hands the cfd back for an import.
int      SyncFdCreate(uint32_t cfd, uint32_t* id_out);   // refs = 1; <0: errno (the container file is left to the caller)
bool     SyncFdRef(uint32_t id);      // one more fd (dup, fork); false: stale id
void     SyncFdUnref(uint32_t id);    // one fd less; the last one releases the container's file
uint32_t SyncFdCfd(uint32_t id);      // container fd for an import, 0 when the exporter instance is gone

int      KSubmit(uint32_t fdop, uint32_t cfd, uint64_t a0, uint64_t a1, uint64_t cookie, uint32_t stride = 0, uint32_t offset = 0);
uint32_t FdPoll(bool sync, uint32_t id, uint32_t want);
void     FdUnarm(bool sync, uint32_t id, uint32_t bits);
uint32_t FdPollKey(bool sync, uint32_t id);        // the poll wait key of such an fd (kind 10, like a drm file)
static const uint32_t FDKEY_SYNC = 0x40000000u, FDKEY_DMA = 0x20000000u;
bool KillContainer(int server = -1);       // rig and settings: end the attached container like a crash; server 0/1, -1 the first
int  Status(char* out, int mx);

// two gpus: server 0 is card0/renderD128, server 1 card1/renderD129. ids of the second
// carry TAG.
static const uint32_t TAG = 0x10000000u;
bool ServerAttached(int server);

}  // namespace KldDri
#endif

// end of file.
