// kld camera bridge, broker side. see kld_v4l2.h. the ring is allocated once
// and kept, so a gone container never frees frames a parked caller still
// reads; a new attach resets the header and free slots and leaves held slots
// alone.

#include "kld_v4l2.h"
#include "kld_auto.h"
#include "kld_broker.h"
#include "pmm.h"
#include "vmm.h"
#include "../proc/scheduler.h"
#include "../proc/spinlock.h"
#include "../linux/ls_internal.h"
#include "../linux/video_dev.h"
#include "../drivers/serial.h"
#include "../../kld/lx_emul/kimpl/lx_v4l2_proto.h"

extern int  LinuxSyscallFutexWakePhys(uint64_t phys_key, int max);
extern void LinuxSyscallV4lWake(uint32_t key);

namespace KldV4l2 {

static const uint64_t PG = 4096;
static Spinlock g_lock;
static uint8_t  g_attached;
static bool     g_attaching;
static uint64_t g_as, g_phys, g_va;
static Spinlock g_walk;                 // held while the container's page tables are walked or changed
static bool     g_as_dead;
static uint32_t g_gen, g_cgen;
struct Slot { Process* task; uint32_t gen, cgen, op, file, cmd, ext_count; uint64_t ext_uptr; bool used, abandoned, has_ext; };
static Slot     g_slot[LXV4L_SLOTS];
static bool     g_file[LXV4L_FILES];    // handed out on this container instance

static bool attached() { return __atomic_load_n(&g_attached, __ATOMIC_ACQUIRE) != 0; }
static lxv4l_hdr*  H() { return (lxv4l_hdr*)PMM::PhysToVirt(g_phys); }
static lxv4l_slot* S(int i) { return (lxv4l_slot*)PMM::PhysToVirt(g_phys + LXV4L_SLOT_OFF(i)); }
static void ring_doorbell() {
    __atomic_add_fetch(&H()->doorbell, 1u, __ATOMIC_SEQ_CST);
    LinuxSyscallFutexWakePhys(g_phys + 4, 4);
}

bool Attached() { return attached(); }
bool FileAlive(uint32_t id) { return attached() && id < LXV4L_FILES && g_file[id]; }
uint32_t FileEvents(uint32_t id) { return FileAlive(id) ? H()->ev[id] : 0x18u /* err|hup */; }

int NodeCount() {
    if (!attached()) return 0;
    int n = 0;
    while (n < (int)LXV4L_NODES && H()->node[n].live) n++;
    return n;
}

bool NodeInfo(int n, char* card, int cap) {
    if (n < 0 || n >= NodeCount()) return false;
    int i = 0;
    while (i < cap - 1 && i < 31 && H()->node[n].card[i]) { card[i] = H()->node[n].card[i]; i++; }
    card[i] = 0;
    return true;
}

int FileAlloc(uint32_t node, uint32_t busy) {
    SpinLockGuard g(g_lock);
    if (!attached() || node >= (uint32_t)NodeCount()) return -19;
    for (uint32_t i = 0; i < LXV4L_FILES; i++) {
        if ((busy & (1u << i)) || g_file[i] || (H()->close_bits & (1u << i))) continue;
        g_file[i] = true;
        H()->ev[i] = 0;
        return (int)i;
    }
    return -23;
}

void FileClose(uint32_t id) {
    {
        SpinLockGuard g(g_lock);
        if (!FileAlive(id)) return;
        g_file[id] = false;
        __atomic_fetch_or(&H()->close_bits, 1u << id, __ATOMIC_SEQ_CST);
    }
    ring_doorbell();
}

int FindByTask(Process* task, uint32_t* gen) {
    if (!task) return -1;
    SpinLockGuard g(g_lock);
    for (int i = 0; i < (int)LXV4L_SLOTS; i++)
        if (g_slot[i].used && g_slot[i].task == task) {
            if (gen) *gen = g_slot[i].gen;
            return i;
        }
    return -1;
}

bool SlotIs(int i, uint32_t op, uint32_t file, uint32_t cmd) {
    if (i < 0 || i >= (int)LXV4L_SLOTS) return false;
    SpinLockGuard g(g_lock);
    return g_slot[i].used && g_slot[i].op == op && g_slot[i].file == file && g_slot[i].cmd == cmd;
}

int Claim(Process* task, uint32_t* gen) {
    SpinLockGuard g(g_lock);
    if (!attached()) return -19;
    for (int i = 0; i < (int)LXV4L_SLOTS; i++) {
        if (g_slot[i].used) continue;
        uint32_t g;
        do { g = ++g_gen; } while (!g);
        g_slot[i].task = task;
        g_slot[i].gen = g;
        g_slot[i].cgen = g_cgen;
        g_slot[i].used = true;
        g_slot[i].abandoned = false;
        g_slot[i].op = g_slot[i].file = g_slot[i].cmd = 0;
        g_slot[i].has_ext = false;
        memset(S(i), 0, PG);
        S(i)->state = LXV4L_S_FREE;
        if (gen) *gen = g;
        return i;
    }
    return -16;
}

uint8_t* Data(int i) { return (uint8_t*)PMM::PhysToVirt(g_phys + LXV4L_DATA_OFF(i)); }
uint64_t DataUserVa(int i) { return g_va + LXV4L_DATA_OFF(i); }

bool Submit(int i, uint32_t gen, uint32_t op, uint32_t file, uint32_t node, uint32_t cmd, uint64_t off, uint64_t len) {
    if (i < 0 || i >= (int)LXV4L_SLOTS) return false;
    {
        SpinLockGuard g(g_lock);
        if (!attached() || !g_slot[i].used || g_slot[i].gen != gen || g_slot[i].cgen != g_cgen) {
            S(i)->result = -19;
            __atomic_store_n(&S(i)->state, LXV4L_S_DONE, __ATOMIC_RELEASE);
            return false;
        }
        g_slot[i].op = op; g_slot[i].file = file; g_slot[i].cmd = cmd;
        lxv4l_slot* s = S(i);
        s->op = op; s->file = file; s->node = node; s->cmd = cmd;
        s->offset = off; s->length = len; s->result = 0; s->map_va = 0;
        __atomic_store_n(&s->state, LXV4L_S_QUEUED, __ATOMIC_RELEASE);
    }
    ring_doorbell();
    return true;
}

void SetExt(int i, uint32_t gen, uint32_t count, uint64_t uptr) {
    if (i < 0 || i >= (int)LXV4L_SLOTS) return;
    SpinLockGuard g(g_lock);
    if (!g_slot[i].used || g_slot[i].gen != gen) return;
    g_slot[i].has_ext = true; g_slot[i].ext_count = count; g_slot[i].ext_uptr = uptr;
}

bool GetExt(int i, uint32_t gen, uint32_t* count, uint64_t* uptr) {
    if (i < 0 || i >= (int)LXV4L_SLOTS) return false;
    SpinLockGuard g(g_lock);
    if (!g_slot[i].used || g_slot[i].gen != gen || !g_slot[i].has_ext) return false;
    if (count) *count = g_slot[i].ext_count;
    if (uptr) *uptr = g_slot[i].ext_uptr;
    return true;
}

bool Ready(uint32_t i) {
    if (!attached() || i >= LXV4L_SLOTS) return true;
    return __atomic_load_n(&S((int)i)->state, __ATOMIC_ACQUIRE) == LXV4L_S_DONE;
}

int64_t Result(int i, uint32_t gen) {
    SpinLockGuard g(g_lock);
    if (!attached() || i < 0 || i >= (int)LXV4L_SLOTS) return -19;
    if (!g_slot[i].used || g_slot[i].gen != gen || g_slot[i].cgen != g_cgen) return -19;
    return S(i)->result;
}

void Release(int i, uint32_t gen) {
    if (i < 0 || i >= (int)LXV4L_SLOTS) return;
    SpinLockGuard g(g_lock);
    if (!g_slot[i].used || g_slot[i].gen != gen) return;
    g_slot[i].used = false;
    g_slot[i].task = nullptr;
    g_slot[i].abandoned = false;
    __atomic_store_n(&S(i)->state, LXV4L_S_FREE, __ATOMIC_RELEASE);
}

void Abandon(int i, uint32_t gen) {
    if (i < 0 || i >= (int)LXV4L_SLOTS) return;
    SpinLockGuard g(g_lock);
    if (!g_slot[i].used || g_slot[i].gen != gen) return;
    g_slot[i].task = nullptr;
    g_slot[i].abandoned = true;
    if (!attached() || __atomic_load_n(&S(i)->state, __ATOMIC_ACQUIRE) == LXV4L_S_DONE)
        g_slot[i].used = false;
}

void TaskGone(Process* task) {
    uint32_t gen = 0;
    int i = FindByTask(task, &gen);
    if (i < 0) return;
    if (attached() && g_slot[i].cgen == g_cgen && g_slot[i].op == LXV4L_OP_OPEN) FileClose(g_slot[i].file);
    Abandon(i, gen);
}

int MapFrames(int i, uint32_t gen, uint64_t* frames, uint64_t pages, uint64_t* cva, uint32_t* cgen) {
    SpinLockCpuGuard wg(g_walk);
    if (g_as_dead) return -19;
    SpinLockGuard g(g_lock);
    if (!attached() || i < 0 || i >= (int)LXV4L_SLOTS || !g_slot[i].used || g_slot[i].gen != gen || g_slot[i].cgen != g_cgen) return -19;
    if (!frames || !pages || pages > (1ull << 20)) return -22;
    uint64_t va = S(i)->map_va;
    if (!va || (va & (PG - 1))) return -22;
    if (va < 0x10000ull || va >= TASK_SIZE || pages > (TASK_SIZE - va) / PG) return -22;
    uint64_t rend = va + pages * PG;
    if (!rend || rend < va) return -22;
    if (va < g_va + LXV4L_PAGES * PG && rend > g_va) return -22;   // never hand the shared ring to a program
    for (uint64_t k = 0; k < pages; k++) {
        uint64_t a = va + k * PG;
        uint64_t fl = KernelVMM::QueryPageFlagsInAddressSpace(g_as, a);
        if ((fl & (PTE_PRESENT | PTE_USER | PTE_WRITABLE)) != (PTE_PRESENT | PTE_USER | PTE_WRITABLE) ||
            (fl & PTE_HUGE)) {
            for (uint64_t j = 0; j < k; j++) PMM::FreeFrame(frames[j]);
            return -22;
        }
        uint64_t f = KernelVMM::QueryMappingInAddressSpace(g_as, a) & ~(PG - 1);
        if (!f || !PMM::IsRamFrame(f) || PMM::GetFrameRefCount(f) == 0) {
            for (uint64_t j = 0; j < k; j++) PMM::FreeFrame(frames[j]);
            return -22;
        }
        if (PMM::GetFrameRefCount(f) >= 0xFF00) {
            for (uint64_t j = 0; j < k; j++) PMM::FreeFrame(frames[j]);
            return -12;
        }
        PMM::RetainFrame(f);
        frames[k] = f;
    }
    *cva = va; *cgen = g_cgen;
    return 0;
}

// put a fresh page in the container's address space where each of these frames
// was, so whatever it writes from now on lands in memory no program sees. the
// caller flushes the tlbs and holds references to the frames.
void CutFrames(uint32_t cgen, uint64_t va, const uint64_t* frames, uint32_t pages) {
    uint64_t as;
    {
        SpinLockGuard g(g_lock);
        if (!attached() || g_cgen != cgen) return;      // that container is gone
        as = g_as;
    }
    bool locked = lsx::mm_lock_as(as);
    for (uint32_t k = 0; k < pages; k++) {
        const uint64_t a = va + (uint64_t)k * PG;
        uint64_t fresh = PMM::AllocFrame();
        if (fresh) memset(PMM::PhysToVirt(fresh), 0, PG);
        bool used = false;
        {
            SpinLockCpuGuard wg(g_walk);
            if (!g_as_dead && g_as == as && (KernelVMM::QueryMappingInAddressSpace(as, a) & ~(PG - 1)) == frames[k]) {
                KernelVMM::UnmapPageInAddressSpace(as, a, true);
                // without memory the container faults on its next write, which stops it too
                used = fresh && KernelVMM::MapPageInAddressSpace(as, a, fresh, PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX);
            }
        }
        if (fresh && !used) PMM::FreeFrame(fresh);
    }
    if (locked) lsx::mm_unlock_as(as);
}

// vmm hook, before the page tables of an address space are freed
void AsDestroyed(uint64_t as) {
    SpinLockCpuGuard wg(g_walk);
    if (as == g_as) g_as_dead = true;
}

static int64_t op_attach(Process* cur, uint64_t va, uint64_t pages) {
    uint64_t as = cur->address_space;
    const char* fam = KldBroker::FamilyOfAddressSpace(as);
    if (!(fam[0] == 'u' && fam[1] == 'v' && fam[2] == 'c' && !fam[3])) return KldBroker::KLD_EPERM;
    if (pages != LXV4L_PAGES || (va & (PG - 1)) || va >= 0x0000800000000000ull - pages * PG) return KldBroker::KLD_EINVAL;
    uint64_t phys;
    {
        SpinLockGuard g(g_lock);
        if (attached() || g_attaching) return KldBroker::KLD_EBUSY;
        g_attaching = true;
        phys = g_phys;
    }
    if (!phys) {
        phys = PMM::AllocContiguous(LXV4L_PAGES);
        if (!phys) {
            SpinLockGuard g(g_lock);
            g_attaching = false;
            return KldBroker::KLD_ENOMEM;
        }
        memset(PMM::PhysToVirt(phys), 0, LXV4L_PAGES * PG);
        SpinLockGuard g(g_lock);
        if (!g_phys) g_phys = phys;
        else phys = g_phys;
    }
    for (uint64_t i = 0; i < pages; i++)
        if (KernelVMM::QueryMappingInAddressSpace(as, va + i * PG)) {
            SpinLockGuard g(g_lock);
            g_attaching = false;
            return KldBroker::KLD_EBUSY;
        }
    uint64_t fl = PTE_PRESENT | PTE_WRITABLE | PTE_USER | PTE_NX;
    bool locked = lsx::mm_lock_as(as);
    uint64_t done = 0;
    for (; done < pages; done++) {
        PMM::RetainFrame(phys + done * PG);    // this container mapping's reference
        if (!KernelVMM::MapPageInAddressSpace(as, va + done * PG, phys + done * PG, fl)) {
            PMM::FreeFrame(phys + done * PG);
            break;
        }
    }
    if (done != pages) {
        for (uint64_t i = 0; i < done; i++) {
            KernelVMM::UnmapPageInAddressSpace(as, va + i * PG, false);
            PMM::FreeFrame(phys + i * PG);
        }
    }
    if (locked) lsx::mm_unlock_as(as);
    if (done != pages) {
        SpinLockGuard g(g_lock);
        g_attaching = false;
        return KldBroker::KLD_ENOMEM;
    }
    {
        SpinLockCpuGuard wg(g_walk);
        SpinLockGuard g(g_lock);
        g_as = as; g_va = va; g_as_dead = false;
        memset(H(), 0, PG);
        H()->magic = LXV4L_MAGIC;
        for (int i = 0; i < (int)LXV4L_SLOTS; i++) {
            if (g_slot[i].used) {
                S(i)->result = -19;
                __atomic_store_n(&S(i)->state, LXV4L_S_DONE, __ATOMIC_RELEASE);
            } else {
                memset(S(i), 0, PG);
                S(i)->state = LXV4L_S_FREE;
            }
        }
        memset(g_file, 0, sizeof(g_file));
        g_cgen++; if (!g_cgen) g_cgen++;
        g_attaching = false;
        __atomic_store_n(&g_attached, 1, __ATOMIC_RELEASE);
    }
    VideoDev::OnAttach();
    return KldBroker::KLD_OK;
}

int64_t Call(Process* cur, uint32_t op, uint64_t a0, uint64_t a1) {
    uint64_t as = cur->address_space;
    if (op == LX_KLD_OP_V4L_ATTACH) return op_attach(cur, a0, a1);
    if (!attached() || g_as != as) return KldBroker::KLD_EPERM;
    if (op == LX_KLD_OP_V4L_DONE) {
        if (a0 >= LXV4L_SLOTS) return KldBroker::KLD_EINVAL;
        {
            SpinLockGuard g(g_lock);
            if (g_slot[a0].used && g_slot[a0].abandoned) g_slot[a0].used = false;
        }
        LinuxSyscallV4lWake((uint32_t)a0);
        return KldBroker::KLD_OK;
    }
    if (op == LX_KLD_OP_V4L_EVENT) {
        for (uint32_t i = 0; i < LXV4L_FILES; i++)
            if (a0 & (1ull << i)) LinuxSyscallV4lWake(0x100u + i);
        return KldBroker::KLD_OK;
    }
    if (op == LX_KLD_OP_V4L_NODES) { VideoDev::OnNodes(); return KldBroker::KLD_OK; }
    if (op == LX_KLD_OP_V4L_CLOSED) {
        if (a0 < LXV4L_FILES) VideoDev::OnClosed((uint32_t)a0);
        return KldBroker::KLD_OK;
    }
    return KldBroker::KLD_EINVAL;
}

void ContainerGone(uint64_t as) {
    {
        SpinLockGuard g(g_lock);
        if (!attached() || g_as != as) return;
        __atomic_store_n(&g_attached, 0, __ATOMIC_RELEASE);
        memset(g_file, 0, sizeof(g_file));
        for (int i = 0; i < (int)LXV4L_SLOTS; i++) {
            if (!g_slot[i].used) continue;
            S(i)->result = -19;
            __atomic_store_n(&S(i)->state, LXV4L_S_DONE, __ATOMIC_RELEASE);
            if (!g_slot[i].task) g_slot[i].used = false;   // abandoned: no caller left to release
        }
    }
    for (uint32_t i = 0; i < LXV4L_SLOTS; i++) LinuxSyscallV4lWake(i);
    for (uint32_t i = 0; i < LXV4L_FILES; i++) LinuxSyscallV4lWake(0x100u + i);
    VideoDev::OnContainerGone();
    VideoDev::OnNodes();
    SerialLogger::Log("[camera] the camera container is gone\r\n");
}

}  // namespace KldV4l2
