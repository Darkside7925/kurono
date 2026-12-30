// the front of the two /dev/dri servers. a laptop with two gpus has two drm
// containers: the first one that attaches is card0/renderD128, the second one
// card1/renderD129. each has its own copy of kld_dri.cpp (KldDriA, KldDriB) and
// neither can see the other's files, objects or fds.
//
// TAG marks what belongs to the second: file, dma-buf and sync ids and container
// fds carry bit 28, request slots bit 8.

#define KLD_DRI_AGAIN
#define KldDri KldDriA
#include "kld_dri.h"
#undef KldDri
#define KldDri KldDriB
#include "kld_dri.h"
#undef KldDri
#undef KLD_DRI_AGAIN
#include "kld_dri.h"
#include "kld_broker.h"
#include "kld_auto.h"
#include "kld_nvidia.h"
#include "pci.h"
#include "kld_dri_proto.h"
#include "../drivers/serial.h"
#include "../linux/dri_dev.h"
#include "../linux/gpu_env.h"
#include "../proc/scheduler.h"

extern void LinuxSyscallDriWake(uint32_t slot);
extern void LinuxSyscallDriFileWake(uint32_t file);
void LinuxSyscallDriWakeB(uint32_t slot)     { LinuxSyscallDriWake(slot | 0x100u); }
void LinuxSyscallDriFileWakeB(uint32_t file) { LinuxSyscallDriFileWake(file | KldDri::TAG); }

namespace KldDri {

static uint64_t g_owner[2];    // the address space each server belongs to, 0 free

static inline bool     B(uint32_t id)   { return (id & TAG) != 0; }
static inline uint32_t in(uint32_t id)  { return id & ~TAG; }
static inline bool     sb(int slot)     { return (slot & 0x100) != 0; }
static inline int      si(int slot)     { return slot & 0xFF; }
static inline int      out(int v, bool b, uint32_t tag) { return b && v >= 0 ? (int)((uint32_t)v | tag) : v; }
#define BY(b, call) ((b) ? KldDriB::call : KldDriA::call)

static bool is_nv(const char* f) { const char* n = "nouveau"; while (*n && *f == *n) { f++; n++; } return *f == *n; }

// the nvidia card is the helper on a laptop whose other gpu drives the panel, so
// it leaves card0 to that one, whichever container comes up first.
static bool other_gpu_starts()
{
    for (int b = 0; b < 256; b++) for (int d = 0; d < 32; d++) for (int f = 0; f < 8; f++) {
        uint16_t ven = PCI::GetVendor((uint8_t)b, (uint8_t)d, (uint8_t)f);
        if (ven == 0xFFFF) { if (!f) break; continue; }
        if (ven == KldNvidia::VENDOR) continue;
        if ((PCI::Read32((uint8_t)b, (uint8_t)d, (uint8_t)f, 0x08) >> 24) != 0x03) continue;
        if (KldAuto::RunningFamilyFor(((uint32_t)b << 16) | ((uint32_t)d << 8) | (uint32_t)f)) return true;
    }
    return false;
}

static int64_t attach(Process* cur, uint32_t op, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{
    uint64_t as = cur->address_space;
    int first = is_nv(KldBroker::FamilyOfAddressSpace(as)) && other_gpu_starts() ? 1 : 0;
    for (int k = first; k < 2; k++) {
        uint64_t none = 0;
        if (!__atomic_compare_exchange_n(&g_owner[k], &none, as, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        int64_t r = k ? KldDriB::Call(cur, op, a0, a1, a2, a3) : KldDriA::Call(cur, op, a0, a1, a2, a3);
        if (!(k ? KldDriB::Attached() : KldDriA::Attached())) __atomic_store_n(&g_owner[k], 0ull, __ATOMIC_RELEASE);
        return r;
    }
    return KldBroker::KLD_EBUSY;
}

// a server whose container left is free again
static void settle(uint64_t as)
{
    if (g_owner[0] == as && !KldDriA::Attached()) __atomic_store_n(&g_owner[0], 0ull, __ATOMIC_RELEASE);
    if (g_owner[1] == as && !KldDriB::Attached()) __atomic_store_n(&g_owner[1], 0ull, __ATOMIC_RELEASE);
}

bool ServerAttached(int server) { return server ? KldDriB::Attached() : KldDriA::Attached(); }
bool Attached() { return KldDriA::Attached() || KldDriB::Attached(); }
void SetNoFlush(bool on) { KldDriA::SetNoFlush(on); KldDriB::SetNoFlush(on); }

int FileAlloc(uint32_t minor) { bool b = minor & 1; return out(BY(b, FileAlloc(minor & ~1u)), b, TAG); }
void FileFree(uint32_t id) { BY(B(id), FileFree(in(id))); }
void FileClose(uint32_t id) { BY(B(id), FileClose(in(id))); }
bool FileAlive(uint32_t id) { return BY(B(id), FileAlive(in(id))); }
uint32_t FileEvBytes(uint32_t id) { return BY(B(id), FileEvBytes(in(id))); }
uint32_t FileMinor(uint32_t id) { return BY(B(id), FileMinor(in(id))) | (B(id) ? 1u : 0u); }
bool MinorAvailable(uint32_t minor) { return BY(minor & 1, MinorAvailable(minor & ~1u)); }

int FindByTask(Process* t)
{
    int s = KldDriA::FindByTask(t);
    return s >= 0 ? s : out(KldDriB::FindByTask(t), true, 0x100);
}

// an open names the node, everything else the file (or the container fd)
static bool route(uint32_t kind, uint32_t* file, uint32_t* cmd)
{
    if (kind == LXDRI_K_OPEN) {
        bool b = *cmd & 1;
        *cmd &= ~1u;
        if (*file != ~0u) *file = in(*file);
        return b;
    }
    bool b = B(*file);
    *file = in(*file);
    return b;
}

int FindBound(Process* t, uint32_t kind, uint32_t file, uint32_t cmd, uint64_t arg, uint64_t mm_off, uint64_t mm_len)
{
    bool b = route(kind, &file, &cmd);
    return out(BY(b, FindBound(t, kind, file, cmd, arg, mm_off, mm_len)), b, 0x100);
}

uint32_t ReqFile(int slot) { uint32_t f = BY(sb(slot), ReqFile(si(slot))); return sb(slot) ? f | TAG : f; }

int Submit(Process* t, uint64_t as, uint32_t kind, uint32_t file, uint32_t cmd, uint64_t arg, uint32_t pid,
           uint32_t tgid, uint32_t euid, uint32_t egid, uint32_t flags, uint64_t mm_off, uint64_t mm_len,
           uint32_t mm_prot, uint32_t mm_flags, uint32_t aux_cfd, uint32_t aux_fd)
{
    bool b = route(kind, &file, &cmd);
    if (aux_cfd && B(aux_cfd) != b) {
        // a buffer of the other gpu: its pages are not in this container. 0 makes the driver say no.
        static bool told;
        if (!told) SerialLogger::Log("[dri] a program tried to import a buffer of the other gpu, not supported\r\n");
        told = true;
        aux_cfd = 0;
    }
    return out(BY(b, Submit(t, as, kind, file, cmd, arg, pid, tgid, euid, egid, flags, mm_off, mm_len, mm_prot,
                            mm_flags, in(aux_cfd), aux_fd)), b, 0x100);
}

bool ReqReady(uint32_t slot) { return BY(sb((int)slot), ReqReady(slot & 0xFF)); }
bool EvReady(uint32_t fid) { return BY(B(fid), EvReady(in(fid))); }

int Poll(int slot, UaReq* ua, Reply* rep)
{
    if (!sb(slot)) return KldDriA::Poll(slot, (KldDriA::UaReq*)ua, (KldDriA::Reply*)rep);
    int r = KldDriB::Poll(si(slot), (KldDriB::UaReq*)ua, (KldDriB::Reply*)rep);
    if (r == POLL_DONE) { rep->file |= TAG; if (rep->exp_cfd) rep->exp_cfd |= TAG; }
    return r;
}
void UaFinish(int slot, const UaReq* ua, int64_t nc)
{
    if (sb(slot)) KldDriB::UaFinish(si(slot), (const KldDriB::UaReq*)ua, nc);
    else KldDriA::UaFinish(slot, (const KldDriA::UaReq*)ua, nc);
}
void Abandon(int slot) { BY(sb(slot), Abandon(si(slot))); }
void Release(int slot) { BY(sb(slot), Release(si(slot))); }
void TaskGone(Process* t) { KldDriA::TaskGone(t); KldDriB::TaskGone(t); }

int64_t Call(Process* cur, uint32_t op, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{
    uint64_t as = cur->address_space;
    if (op == LX_KLD_OP_DRI_ATTACH) return attach(cur, op, a0, a1, a2, a3);
    int64_t r = BY(__atomic_load_n(&g_owner[1], __ATOMIC_ACQUIRE) == as, Call(cur, op, a0, a1, a2, a3));
    if (op == LX_KLD_OP_DRI_DETACH) settle(as);
    return r;
}
// each server drops everything when any container leaves, so only its own may tell it
void ContainerGone(uint64_t as)
{
    if (g_owner[0] == as) KldDriA::ContainerGone(as);
    if (g_owner[1] == as) KldDriB::ContainerGone(as);
    settle(as);
}
void AsDestroyed(uint64_t as) { KldDriA::AsDestroyed(as); KldDriB::AsDestroyed(as); settle(as); }
bool RangeIsContainerMapping(uint64_t as, uint64_t va, uint64_t len)
{
    return KldDriA::RangeIsContainerMapping(as, va, len) || KldDriB::RangeIsContainerMapping(as, va, len);
}

int ObjResolve(const Reply* rep, uint64_t max_pages, uint64_t* frames, uint64_t* n, uint64_t* pte)
{
    return B(rep->file) ? KldDriB::ObjResolve((const KldDriB::Reply*)rep, max_pages, frames, n, pte)
                        : KldDriA::ObjResolve((const KldDriA::Reply*)rep, max_pages, frames, n, pte);
}
void FramesRelease(const uint64_t* frames, uint64_t n) { KldDriA::FramesRelease(frames, n); }

int DmabufCreate(const Reply* rep, uint32_t cfd, uint32_t* id)
{
    if (!B(cfd)) return KldDriA::DmabufCreate((const KldDriA::Reply*)rep, cfd, id);
    int r = KldDriB::DmabufCreate((const KldDriB::Reply*)rep, in(cfd), id);
    if (r >= 0) *id |= TAG;
    return r;
}
void     DmabufRelease(uint32_t cfd) { BY(B(cfd), DmabufRelease(in(cfd))); }
bool     DmabufRef(uint32_t id) { return BY(B(id), DmabufRef(in(id))); }
void     DmabufUnref(uint32_t id) { BY(B(id), DmabufUnref(in(id))); }
uint32_t DmabufPages(uint32_t id) { return BY(B(id), DmabufPages(in(id))); }
uint32_t DmabufCfd(uint32_t id) { uint32_t c = BY(B(id), DmabufCfd(in(id))); return c && B(id) ? c | TAG : c; }
int      DmabufFrames(uint32_t id, uint64_t first, uint64_t n, uint64_t* fr, uint64_t* pte)
{
    return BY(B(id), DmabufFrames(in(id), first, n, fr, pte));
}
uint64_t DmabufFrame(uint32_t id, uint32_t page) { return BY(B(id), DmabufFrame(in(id), page)); }

int SyncFdCreate(uint32_t cfd, uint32_t* id)
{
    int r = BY(B(cfd), SyncFdCreate(in(cfd), id));
    if (r >= 0 && B(cfd)) *id |= TAG;
    return r;
}
bool     SyncFdRef(uint32_t id) { return BY(B(id), SyncFdRef(in(id))); }
void     SyncFdUnref(uint32_t id) { BY(B(id), SyncFdUnref(in(id))); }
uint32_t SyncFdCfd(uint32_t id) { uint32_t c = BY(B(id), SyncFdCfd(in(id))); return c && B(id) ? c | TAG : c; }

int KSubmit(uint32_t op, uint32_t cfd, uint64_t a0, uint64_t a1, uint64_t cookie, uint32_t stride, uint32_t offset)
{
    return BY(B(cfd), KSubmit(op, in(cfd), a0, a1, cookie, stride, offset));
}
uint32_t FdPoll(bool sync, uint32_t id, uint32_t want) { return BY(B(id), FdPoll(sync, in(id), want)); }
void     FdUnarm(bool sync, uint32_t id, uint32_t bits) { BY(B(id), FdUnarm(sync, in(id), bits)); }
uint32_t FdPollKey(bool sync, uint32_t id) { uint32_t k = BY(B(id), FdPollKey(sync, in(id))); return B(id) ? k | TAG : k; }

bool KillContainer(int server)
{
    if (server == 0) return KldDriA::KillContainer();
    if (server == 1) return KldDriB::KillContainer();
    if (KldDriA::Attached()) return KldDriA::KillContainer();
    return KldDriB::KillContainer();
}

int Status(char* o, int mx)
{
    int n = KldDriA::Status(o, mx);
    if (!KldDriB::Attached() || n < 0 || n > mx - 8) return n;
    o[n++] = ' '; o[n++] = '|'; o[n++] = ' ';
    return n + KldDriB::Status(o + n, mx - n);
}

}  // namespace KldDri

namespace DriDev {
void OnAttachB(uint64_t as, uint32_t minors, const char* family) { OnAttach(as, minors, family, 1); }
void OnDetachB() { OnDetach(1); }
void KDoneB(uint32_t fdop, uint64_t cookie, int64_t result)
{
    // a cpu-read cookie is the compositor's own ticket, the others name an fd of this server
    KDone(fdop, fdop == LXDRI_FDOP_CPU_READ ? cookie : cookie | KldDri::TAG, result);
}
}  // namespace DriDev

// end of file.
