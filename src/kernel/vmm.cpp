#include "vmm.h"
#include "kmap.h"   // high-half direct map
#include "../drivers/serial.h"
#include "../proc/cgroup.h"     // memory.max charge on user page maps
#include "../proc/scheduler.h"  // current task -> charging cgroup
#include "pmm.h"                // ram top - the hardened walks bound every table deref
#include "panic.h"
#include "../proc/smp.h"        // fork tlb shootdown
#include "../linux/ls_internal.h"   // mm_lock_as for the fork COW demotion

//  virtual memory manager implementation (x86_64 4-level paging)

uint64_t KernelVMM::pml4_phys = 0;

// kernel image link range (a high-half address, outside the identity map).
extern "C" uint8_t kernel_start;
extern "C" uint8_t kernel_end;

// kmemx's compressed-leaf lifecycle callbacks (see vmm.h). null when the
// engine never initialized, so every hook site is a single pointer test.
//
static KernelVMM::KmemxForgetHook   g_kmemx_forget   = nullptr;
static KernelVMM::KmemxProtHook     g_kmemx_prot     = nullptr;
static KernelVMM::KmemxPreCloneHook g_kmemx_preclone = nullptr;

void KernelVMM::SetKmemxHooks(KmemxForgetHook forget, KmemxProtHook prot,
                              KmemxPreCloneHook preclone) {
    g_kmemx_forget   = forget;
    g_kmemx_prot     = prot;
    g_kmemx_preclone = preclone;
}

// the memory cgroup chokepoint. every user page mapped into a process is charged to
// the current task's cgroup, and recorded per address space so frees uncharge the
// right account.
volatile uint64_t g_cpu_cr3[SMP_MAX_CPUS];   // [asdead], see NoteCr3
volatile uint64_t g_cpu_cr3_next[SMP_MAX_CPUS];   // the root a cpu is about to load, written before the mov
static inline uint32_t current_cgroup_id() {
    Process* cur = Scheduler::GetCurrentProcess();
    return cur ? cur->cgroup_id : 0;
}

// forwarded: the non-demoting leaf walk is defined with the kmemx primitives
// below, but the unmap path uses it for its hardened root/table bounds.
static uint64_t* leaf_pte_nodemote(uint64_t root_phys, uint64_t virt_addr);

// every managed frame is reached through the high-half direct map when
// kurono.directmap=1, else through the boot identity map.
static inline uint64_t* phys_to_virt(uint64_t phys) {
    return (uint64_t*)PMM::PhysToVirt(phys);
}

static inline uint64_t virt_to_phys(void* virt) {
    return PMM::VirtToPhys(virt);
}

// the pmm manages ram above the old 16 gb limit, and user page tables copy the kernel
// identity map. a user page inside that map would shadow a live kernel frame, so the
// whole identity range is refused except fixed overlay windows.
static bool user_va_shadows_managed_ram(uint64_t va, uint64_t bytes) {
    const uint64_t lo  = 0;
    const uint64_t top = PMM::IDENTITY_CEIL_BYTES;
    if (bytes == 0) return false;
    // the kernel image and the direct map live in the canonical high half,
    // outside the identity map. nothing user mode maps may land on them.
    {
        uint64_t klo = (uint64_t)&kernel_start, khi = (uint64_t)&kernel_end;
        uint64_t end = va + bytes;
        if (end < va) end = ~0ULL;
        if (va < khi && klo < end) {
            SerialLogger::Log("[idalias] refused user map over the kernel link range\r\n");
            return true;
        }
        if (va < KERNEL_DIRECT_BASE + KERNEL_DIRECT_SIZE && KERNEL_DIRECT_BASE < end) {
            SerialLogger::Log("[idalias] refused user map over the kernel direct map\r\n");
            return true;
        }
    }
    uint64_t end = va + bytes;
    if (end < va) end = ~0ULL;
    if (end <= lo || va >= top) return false;
    uint64_t a = va < lo ? lo : va;
    uint64_t b = end > top ? top : end;
    if (PMM::IsUserOverlayRange(a & ~0xFFFULL, (b + 0xFFFULL) & ~0xFFFULL)) return false;
    static uint32_t s_logs = 0;
    if (s_logs < 16) {
        s_logs++;
        SerialLogger::Log("[idalias] refused user map va=0x");
        SerialLogger::LogHex64(va);
        SerialLogger::Log(" bytes=0x");
        SerialLogger::LogHex64(bytes);
        SerialLogger::Log(" (inside the kernel identity map, outside the user windows)\r\n");
    }
    return true;
}

static uint64_t current_cr3() {
    uint64_t cr3;
    asm volatile("mov %%cr3, %0" : "=r"(cr3));
    return cr3 & ~0xFFFULL;
}

// extract 9-bit index at each paging level from a virtual address
static inline uint16_t pml4_index(uint64_t vaddr) { return (vaddr >> 39) & 0x1FF; }
static inline uint16_t pdpt_index(uint64_t vaddr) { return (vaddr >> 30) & 0x1FF; }
static inline uint16_t pd_index(uint64_t vaddr)   { return (vaddr >> 21) & 0x1FF; }
static inline uint16_t pt_index(uint64_t vaddr)   { return (vaddr >> 12) & 0x1FF; }

// a lightweight reader count around user page-table walks. a table unlinked by munmap
// must not be reused while a cpu is still walking it, and an interrupt can suspend a
// walk between loading a pointer and using it.
static bool g_ptfree_on = false;
// one counter per cache line: every vmm walk on every cpu does a locked add/sub
// here, so a shared line would false-share across the whole machine.
struct alignas(64) PtWalkCtr { uint32_t n; uint32_t pad[15]; };
static PtWalkCtr g_pt_walk_nest[SMP_MAX_CPUS];
static inline uint32_t pt_walk_cpu() {
    uint32_t c = SMP::CpuIndex();
    return c < SMP_MAX_CPUS ? c : 0;
}
static inline void pt_walk_enter() {
    if (!g_ptfree_on) return;   // one predictable branch when reclaim is off
    __atomic_add_fetch(&g_pt_walk_nest[pt_walk_cpu()].n, 1u, __ATOMIC_SEQ_CST);
}
static inline void pt_walk_leave() {
    if (!g_ptfree_on) return;
    __atomic_sub_fetch(&g_pt_walk_nest[pt_walk_cpu()].n, 1u, __ATOMIC_SEQ_CST);
}
// walk sections never block, sleep or yield (the vmm walks are straight-line
// u64 loads + the store in the Kmemx* helpers), so a counter is held for a few
// hundred cycles at most; a drain that finds one set DEFERS (never spins).
//
bool KernelVMM::SetPageTableReclaim(bool on) {
    if (on) {
        uint64_t cr4;
        __asm__ __volatile__("mov %%cr4, %0" : "=r"(cr4));
        if (cr4 & (1ull << 17)) {   // CR4.PCIDE: a same-PCID cr3 write is NOT a full psc flush
            SerialLogger::Log("[ptfree] CR4.PCIDE is set: table reclaim refused\r\n");
            on = false;
        }
    }
    g_ptfree_on = on;
    return on;
}
bool KernelVMM::PageTableWalkQuiescent() {
    if (!g_ptfree_on) return true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);   // order the unlink's store before the reads
    for (uint32_t c = 0; c < SMP::CpuCount() && c < SMP_MAX_CPUS; c++)
        if (__atomic_load_n(&g_pt_walk_nest[c].n, __ATOMIC_ACQUIRE)) return false;
    return true;
}
namespace {
// one reader section per vmm walk entry point; nesting is counted.
struct PtWalk {
    PtWalk()  { pt_walk_enter(); }
    ~PtWalk() { pt_walk_leave(); }
    PtWalk(const PtWalk&) = delete;
    PtWalk& operator=(const PtWalk&) = delete;
};
}  // namespace

// debug guards for page-table frame lifetime, enabled by kurono.ptaudit=1. each table
// frame carries a flag and parent count, and the checks catch a leaf mapping a table,
// a table freed under a parent, or garbage in a root.
static constexpr int AS_REG_MAX = 2048;
static uint64_t g_as_reg[AS_REG_MAX];
static uint64_t g_as_created = 0, g_as_destroyed = 0;

static constexpr uint16_t TAB_FLAG      = 0x8000;
static constexpr uint16_t TAB_LINK_MASK = 0x7FFF;
static uint16_t* g_tab = nullptr;
static uint64_t  g_tab_frames = 0;
static uint64_t  g_audit_ft[SMP_MAX_CPUS];   // table being freed through the tree path

static inline uint64_t entry_phys_mask(uint64_t entry) {
    return entry & 0x000FFFFFFFFFF000ULL;
}
static inline uint16_t tab_get(uint64_t phys) {
    uint64_t idx = phys >> 12;
    return (g_tab && idx < g_tab_frames) ? g_tab[idx] : 0;
}
static inline bool tab_is(uint64_t phys) { return (tab_get(phys) & TAB_FLAG) != 0; }
static inline uint16_t tab_links(uint64_t phys) { return tab_get(phys) & TAB_LINK_MASK; }
static inline void tab_note_alloc(uint64_t phys) {
    uint64_t idx = phys >> 12;
    if (g_tab && idx < g_tab_frames) g_tab[idx] = TAB_FLAG;
}
static inline void tab_note_link(uint64_t phys) {
    uint64_t idx = phys >> 12;
    if (!g_tab || idx >= g_tab_frames) return;
    uint16_t n = g_tab[idx] & TAB_LINK_MASK;
    if (n < TAB_LINK_MASK) n++;
    g_tab[idx] = TAB_FLAG | n;
}
static inline void tab_note_free(uint64_t phys) {
    uint64_t idx = phys >> 12;
    if (g_tab && idx < g_tab_frames) g_tab[idx] = 0;
}
// the quarantine clears the table marker when it releases a table frame (belt and
// braces: the unlink already did, so a stale flag cannot outlive the table).
// PTAUDIT only; a no-op otherwise.
void KernelVMM::TableFrameFreeNote(uint64_t phys) { tab_note_free(phys & ~0xFFFULL); }
// kurono.pttrace=1 keeps the last leaf write and table event of each frame in a small event ring. The
// dump names the caller that first mapped the frame as a user leaf, and the table alloc that reused
// it. It is armed only with ptaudit, and it stays in memory, so there is no serial spam.
enum { PT_LEAF = 1, PT_CLONE, PT_PROT, PT_KMEMX, PT_TABALLOC, PT_COPY, PT_QUAR };
struct PtEvent {
    uint64_t seq, phys, va, root, ra0, ra1;
    uint32_t flags, kind;
};
static constexpr int PT_RING = 4096;
static PtEvent  g_pt_ev[PT_RING];
static uint64_t g_pt_seq = 0;
static uint32_t* g_leaf_seq = nullptr;
static uint32_t* g_tab_seq = nullptr;

static uint64_t ptw_event(uint32_t kind, uint64_t phys, uint64_t va,
                          uint64_t root, uint64_t flags) {
    if (!g_leaf_seq) return 0;
    uint64_t i = phys >> 12;
    if (i >= g_tab_frames) return 0;
    uint64_t q = __atomic_add_fetch(&g_pt_seq, 1, __ATOMIC_RELAXED);
    if (kind == PT_TABALLOC) g_tab_seq[i] = (uint32_t)q;
    else                     g_leaf_seq[i] = (uint32_t)q;
    PtEvent& e = g_pt_ev[q & (PT_RING - 1)];
    e.seq = q; e.phys = phys; e.va = va; e.root = root;
    e.ra0 = (uint64_t)(uintptr_t)__builtin_return_address(0);
    e.ra1 = 0;   // ra(1) is not reliable without frame pointers
    e.flags = (uint32_t)flags; e.kind = kind;
    return q;
}

static uint32_t* g_quar_seq = nullptr;      // last enqueue seq per frame
static uint32_t* g_quar_ra  = nullptr;      // enqueue caller per frame
static uint8_t*  g_quar_live = nullptr;     // frame is sitting in the quarantine
static uint64_t  g_audit_fq[SMP_MAX_CPUS];  // queue release in progress

void KernelVMM::PtQuarantineEvent(uint64_t phys, uint64_t caller) {
    uint64_t q = ptw_event(PT_QUAR, phys, caller, 0, 0);
    uint64_t i = phys >> 12;
    if (g_quar_seq && i < g_tab_frames && q) {
        g_quar_seq[i] = (uint32_t)q;
        g_quar_ra[i]  = (uint32_t)caller;
        g_quar_live[i] = 1;
    }
}
void KernelVMM::PtQuarantineRelease(uint64_t phys) {
    uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS) cpu = 0;
    g_audit_fq[cpu] = phys;
}
void KernelVMM::PtQuarantineDone(uint64_t phys) {
    uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS) cpu = 0;
    g_audit_fq[cpu] = 0;
    uint64_t i = phys >> 12;
    if (g_quar_live && i < g_tab_frames) g_quar_live[i] = 0;
}

void KernelVMM::PtHistory(uint64_t phys) {
    if (!g_leaf_seq) return;
    uint64_t i = phys >> 12;
    if (i >= g_tab_frames) return;
    uint32_t ls = g_leaf_seq[i], ts = g_tab_seq[i];
    SerialLogger::Log("[pthist] phys=0x"); SerialLogger::LogHex64(phys);
    SerialLogger::Log(" leaf_seq="); SerialLogger::LogDec(ls);
    SerialLogger::Log(" tab_seq="); SerialLogger::LogDec(ts);
    if (g_quar_seq) {
        SerialLogger::Log(" quar_seq="); SerialLogger::LogDec(g_quar_seq[i]);
        SerialLogger::Log(" quar_ra=0x"); SerialLogger::LogHex(g_quar_ra[i]);
        SerialLogger::Log(" quar_live="); SerialLogger::LogDec(g_quar_live[i]);
    }
    SerialLogger::Log("\r\n");
    int shown = 0;
    for (int n = 0; n < PT_RING && shown < 10; n++) {
        const PtEvent& e = g_pt_ev[n];
        if (!e.seq) continue;
        bool hit = (e.phys == phys) || (ls && (uint32_t)e.seq == ls) ||
                   (ts && (uint32_t)e.seq == ts);
        if (!hit) continue;
        const char* k = e.kind == PT_LEAF ? "leaf" : e.kind == PT_CLONE ? "clone" :
                        e.kind == PT_PROT ? "prot" : e.kind == PT_KMEMX ? "kmemx" :
                        e.kind == PT_TABALLOC ? "taballoc" : e.kind == PT_QUAR ? "quar" : "copy";
        SerialLogger::Log("[pthist]  "); SerialLogger::Log(k);
        SerialLogger::Log(" seq="); SerialLogger::LogDec((uint32_t)e.seq);
        SerialLogger::Log(" va=0x"); SerialLogger::LogHex64(e.va);
        SerialLogger::Log(" root=0x"); SerialLogger::LogHex64(e.root);
        SerialLogger::Log(" fl=0x"); SerialLogger::LogHex(e.flags);
        SerialLogger::Log(" ra0=0x"); SerialLogger::LogHex64(e.ra0);
        SerialLogger::Log(" ra1=0x"); SerialLogger::LogHex64(e.ra1);
        SerialLogger::Log("\r\n");
        shown++;
    }
}

// L1 page-table growth trace (kurono.vmatrace=1): a per-cpu map origin is read
// when a user paging structure is allocated, so the census can tell whether the
// 2 MiB VAs march upward or scatter and which mapping path asked. no behaviour
// change when off; the state is a bounded side table.
bool g_kvmm_vmtrace = false;
static uint8_t g_vm_origin[SMP_MAX_CPUS];
static uint64_t g_vm_events = 0, g_vm_lvl[5] = {}, g_vm_org[KernelVMM::VMO_KIND] = {};
static uint64_t g_vm_min2m = ~0ull, g_vm_max2m = 0, g_vm_back = 0, g_vm_forward = 0;
static constexpr int VM_SEEN = 8192;
static uint64_t g_vm_seen[VM_SEEN];
static uint64_t g_vm_newva = 0, g_vm_reuseva = 0;
struct VmTabEv { uint64_t va2m; uint8_t lvl, org; };
static constexpr int VM_RING = 4096;
static VmTabEv g_vm_ring[VM_RING];
static uint32_t g_vm_ring_n = 0, g_vm_ring_i = 0;

void KernelVMM::SetVmTrace(bool on) { g_kvmm_vmtrace = on; }
void KernelVMM::VmOriginSet(uint8_t o) {
    uint32_t c = SMP::CpuIndex();
    if (c >= SMP_MAX_CPUS) c = 0;
    g_vm_origin[c] = o;
}
uint8_t KernelVMM::VmOriginGet() {
    uint32_t c = SMP::CpuIndex();
    if (c >= SMP_MAX_CPUS) c = 0;
    return g_vm_origin[c];
}
void KernelVMM::VmTableNote(uint64_t virt_addr, int level) {
    if (!g_kvmm_vmtrace) return;
    uint64_t va2m = virt_addr & ~0x1FFFFFULL;
    uint8_t org = VmOriginGet();
    if (org >= VMO_KIND) org = VMO_OTHER;
    g_vm_events++;
    if (level >= 1 && level <= 4) g_vm_lvl[level]++;
    g_vm_org[org]++;
    if (va2m < g_vm_min2m) g_vm_min2m = va2m;
    if (va2m >= g_vm_max2m) { g_vm_max2m = va2m; g_vm_forward++; }
    else g_vm_back++;
    // fresh 2 MiB VA vs a VA seen before (open addressing, trace only).
    {
        uint64_t h = (va2m >> 21) & (VM_SEEN - 1);
        bool found = false;
        for (int k = 0; k < 16; k++) {
            uint64_t slot = g_vm_seen[(h + k) & (VM_SEEN - 1)];
            if (slot == va2m) { found = true; break; }
            if (slot == 0) { g_vm_seen[(h + k) & (VM_SEEN - 1)] = va2m; break; }
        }
        if (found) g_vm_reuseva++; else g_vm_newva++;
    }
    g_vm_ring[g_vm_ring_i].va2m = va2m;
    g_vm_ring[g_vm_ring_i].lvl = (uint8_t)level;
    g_vm_ring[g_vm_ring_i].org = org;
    g_vm_ring_i = (g_vm_ring_i + 1) % VM_RING;
    if (g_vm_ring_n < VM_RING) g_vm_ring_n++;
}
void KernelVMM::VmTraceDump() {
    if (!g_kvmm_vmtrace) return;
    SerialLogger::Log("[vmtrace] tabs pml4="); SerialLogger::LogDec((int)g_vm_lvl[1]);
    SerialLogger::Log(" pdpt="); SerialLogger::LogDec((int)g_vm_lvl[2]);
    SerialLogger::Log(" pd="); SerialLogger::LogDec((int)g_vm_lvl[3]);
    SerialLogger::Log(" pt="); SerialLogger::LogDec((int)g_vm_lvl[4]);
    SerialLogger::Log(" events="); SerialLogger::LogDec((int)g_vm_events);
    SerialLogger::Log(" min2m="); SerialLogger::LogHex64(g_vm_min2m == ~0ull ? 0 : g_vm_min2m);
    SerialLogger::Log(" max2m="); SerialLogger::LogHex64(g_vm_max2m);
    SerialLogger::Log(" newva="); SerialLogger::LogDec((int)g_vm_newva);
    SerialLogger::Log(" reuseva="); SerialLogger::LogDec((int)g_vm_reuseva);
    SerialLogger::Log(" back="); SerialLogger::LogDec((int)g_vm_back);
    SerialLogger::Log(" forward="); SerialLogger::LogDec((int)g_vm_forward);
    uint64_t bins[8] = {};
    if (g_vm_max2m > g_vm_min2m) {
        uint64_t n2m = (g_vm_max2m - g_vm_min2m) / 0x200000ull + 1ull;
        for (uint32_t k = 0; k < g_vm_ring_n; k++) {
            uint64_t idx = (g_vm_ring[k].va2m - g_vm_min2m) / 0x200000ull;
            uint64_t b = (idx * 8ull) / n2m;
            bins[b > 7 ? 7 : b]++;
        }
    } else if (g_vm_ring_n) bins[0] = g_vm_ring_n;
    SerialLogger::Log(" hist=");
    for (int k = 0; k < 8; k++) { SerialLogger::LogDec((int)bins[k]); SerialLogger::Log(k == 7 ? "\r\n" : ","); }
    static const char* kOrg[VMO_KIND] = {"other","anon","fd","fault","brk","mremap","stack"};
    SerialLogger::Log("[vmtrace] origin");
    for (int k = 0; k < VMO_KIND; k++) {
        SerialLogger::Log(" "); SerialLogger::Log(kOrg[k]);
        SerialLogger::Log("="); SerialLogger::LogDec((int)g_vm_org[k]);
    }
    SerialLogger::Log(" last=");
    for (int k = 0; k < 4 && k < (int)g_vm_ring_n; k++) {
        const VmTabEv& e = g_vm_ring[(g_vm_ring_i + VM_RING - 1 - k) % VM_RING];
        SerialLogger::LogHex64(e.va2m);
        SerialLogger::Log("/"); SerialLogger::LogDec(e.lvl);
        SerialLogger::Log(k == 3 ? "\r\n" : ",");
    }
}
static void audit_hit(const char* what, uint64_t va, uint64_t phys,
                      uint16_t links, uint64_t ra) {
    static uint32_t s_hits = 0;
    s_hits++;
    if (s_hits <= 32) {
        SerialLogger::Log("[PTAUDIT] "); SerialLogger::Log(what);
        SerialLogger::Log(" va=0x"); SerialLogger::LogHex64(va);
        SerialLogger::Log(" phys=0x"); SerialLogger::LogHex64(phys);
        SerialLogger::Log(" links="); SerialLogger::LogDec(links);
        SerialLogger::Log(" ra=0x"); SerialLogger::LogHex64(ra);
        SerialLogger::Log("\r\n");
    } else if (s_hits == 33) {
        SerialLogger::Log("[PTAUDIT] further hits suppressed\r\n");
    }
}

// a table free done by free_user_tree/destroy sets the per-cpu marker; any
// other free of a frame that is still a paging structure is an alias.
static bool audit_free_guard(uint64_t phys, uint64_t ra) {
    uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS) cpu = 0;
    {
        uint64_t i = phys >> 12;
        if (g_quar_live && i < g_tab_frames && g_quar_live[i] &&
            g_audit_fq[cpu] != phys) {
            audit_hit("free-queued", 0, phys, 0, ra);
            // report only: refusing the free would mask the double owner this check is meant
            // to catch, so leave it to the real accounting.
            return false;
        }
    }
    uint16_t v = tab_get(phys);
    if (!(v & TAB_FLAG)) return false;
    uint16_t links = v & TAB_LINK_MASK;
    if (g_audit_ft[cpu] == phys) {
        if (links > 1) {
            audit_hit("free-shared", 0, phys, links, ra);
            return true;   // a parent in another root still points here
        }
        tab_note_free(phys);
        return false;
    }
    audit_hit("free-nontable", 0, phys, links, ra);
    return true;   // leaf/quarantine path trying to free a live paging structure
}

bool KernelVMM::IsTableFrame(uint64_t phys) { return tab_is(phys); }

// a frame still owned by the quarantine must not be bulk-cleared: the queue's
// deferred FreeFrame is the reference that keeps it alive.
[[maybe_unused]] static bool audit_bulk_free_guard(uint64_t phys) {
    uint64_t i = phys >> 12;
    if (!g_quar_live || i >= g_tab_frames || !g_quar_live[i]) return false;
    audit_hit("bulk-free-queued", 0, phys, 0,
              (uint64_t)(uintptr_t)__builtin_return_address(0));
    return true;
}

// does any live user pt still have a 4kb leaf pointing at phys? the reverse of
// the map-time assert: a frame that a user can still write must never become a
// paging structure. racy read-only walk, bounded.
static constexpr uint64_t AUDIT_SCAN_BUDGET = 1ULL << 20;
static bool audit_leaf_walk(uint64_t table_phys, int level, uint64_t target,
                            uint64_t va_base, uint64_t* out_va, uint64_t* budget) {
    PtWalk _pw;   // PTAUDIT may run with ptfree: never deref a recycled table
    if (--*budget == 0) return false;
    const uint64_t* t = phys_to_virt(table_phys);
    for (int i = 0; i < 512; i++) {
        uint64_t e = t[i];
        if (!(e & PTE_PRESENT) || !(e & PTE_USER)) continue;
        uint64_t c = entry_phys_mask(e);
        if (c / PAGE_SIZE >= PMM::GetPhysTop() / PAGE_SIZE) continue;
        uint64_t va = va_base | ((uint64_t)i << (12 + 9 * (level - 1)));
        if (level > 1) {
            if (e & PTE_HUGE) continue;
            if (audit_leaf_walk(c, level - 1, target, va, out_va, budget)) return true;
        } else if (!(e & PTE_HUGE) && c == target) {
            *out_va = va;
            return true;
        }
    }
    return false;
}
static bool audit_user_leaf(uint64_t phys, uint64_t* out_root, uint64_t* out_va) {
    uint64_t budget = AUDIT_SCAN_BUDGET;
    uint64_t nframes = PMM::GetPhysTop() / PAGE_SIZE;
    uint64_t kroot = KernelVMM::GetPML4();
    if (kroot && kroot / PAGE_SIZE < nframes) {
        if (audit_leaf_walk(kroot, 4, phys, 0, out_va, &budget)) {
            *out_root = kroot;
            return true;
        }
    }
    for (int i = 0; i < AS_REG_MAX; i++) {
        uint64_t root = __atomic_load_n(&g_as_reg[i], __ATOMIC_RELAXED);
        if (!root || root / PAGE_SIZE >= nframes) continue;
        if (audit_leaf_walk(root, 4, phys, 0, out_va, &budget)) {
            *out_root = root;
            return true;
        }
        if (budget == 0) break;
    }
    return false;
}

// allocate a zeroed 4kb page for a page table
static uint64_t alloc_table_page() {
    uint64_t frame = 0;
    for (int tries = 0; tries < 4; tries++) {
        frame = PMM::AllocFrame();
        if (frame == 0) {
            SerialLogger::Log("VMM: FATAL - cannot allocate page table frame!\r\n");
            return 0;
        }
        if (g_tab) {
            uint16_t v = tab_get(frame);
            if ((v & TAB_FLAG) && (v & TAB_LINK_MASK)) {
                audit_hit("alloc-linked", 0, frame, v & TAB_LINK_MASK,
                          (uint64_t)(uintptr_t)__builtin_return_address(0));
                KernelVMM::PtHistory(frame);
                continue;   // leak it: still linked from a root we did not free
            }
            if (v & TAB_FLAG) tab_note_free(frame);   // stale marker, safe to reuse
            uint64_t ur = 0, uva = 0;
            if (audit_user_leaf(frame, &ur, &uva)) {
                audit_hit("alloc-userleaf", uva, frame, 0,
                          (uint64_t)(uintptr_t)__builtin_return_address(0));
                KernelVMM::PtHistory(frame);
                continue;   // a user leaf can still write it: never a table
            }
        }
        break;
    }
    if (frame == 0) return 0;
    // zero it (identity-mapped, so we can just use the physical address)
    uint8_t* p = (uint8_t*)phys_to_virt(frame);
    for (int i = 0; i < 4096; i++) p[i] = 0;
    if (g_tab) tab_note_alloc(frame);
    ptw_event(PT_TABALLOC, frame, 0, 0, 0);
    return frame;
}

// physical frame address of a page-table entry: bits 12..51. masking only the
// low 12 bits kept NX (bit 63), so clone_user_tree retained "phys | NX" - an
// out-of-range frame, a silent no-op - and every NX page (all stack and heap)
// stayed at refcount 1 after fork. the cow handler then saw a sole owner and
// made the page writable without copying, so parent and child wrote the same
// stack: firefox's main process returned to 0 out of _Fork.
static inline uint64_t entry_phys(uint64_t entry) {
    return entry & 0x000FFFFFFFFFF000ULL;
}

static inline uint64_t entry_flags(uint64_t entry) {
    return entry & (0xFFFULL | PTE_NX);
}

static uint64_t copy_table_page(uint64_t src_phys) {
    uint64_t new_table = alloc_table_page();
    if (!new_table) return 0;
    ptw_event(PT_COPY, new_table, src_phys, 0, 0);

    memcpy(phys_to_virt(new_table), phys_to_virt(src_phys), PAGE_SIZE);
    return new_table;
}

// entry_phys keeps only bits 12..51. masking with `entry & ~0xFFF` keeps bit 63,
// so an NX leaf becomes an address past ram top and FreeFrame silently ignores it.
static void free_user_tree(uint64_t table_phys, int level) {
    uint64_t* table = phys_to_virt(table_phys);
    for (int index = 0; index < 512; index++) {
        uint64_t entry = table[index];
        if (!(entry & PTE_PRESENT) || !(entry & PTE_USER)) continue;

        uint64_t child_phys = entry_phys(entry);
        if (level > 1 && !(entry & PTE_HUGE)) {
            free_user_tree(child_phys, level - 1);
        } else if (!(entry & PTE_HUGE)) {
            // the leaf pte goes away with this tree, so clear the mapped bit and let the frame be handed out again.
            PMM::MarkFrameMapped(child_phys, false);
            PMM::FreeFrame(child_phys);
        }
    }
    {
        uint32_t cpu = SMP::CpuIndex();
        if (cpu >= SMP_MAX_CPUS) cpu = 0;
        uint64_t prev = g_audit_ft[cpu];
        g_audit_ft[cpu] = table_phys;
        PMM::FreeFrame(table_phys);
        g_audit_ft[cpu] = prev;
    }
}

// a table with no present entry is not copied into a fork child; the child faults in
// a new one later. a table with only supervisor entries still counts and is copied.
// kurono.forkskip=0 copies everything.
static bool g_fork_skip_empty = true;
void KernelVMM::SetForkSkipEmpty(bool on) { g_fork_skip_empty = on; }
static const uint64_t CLONE_EMPTY = 1;   // clone_user_tree: nothing to link
// a failed clone frees its half-built table with free_user_tree, but the entries
// from the failing index on are still the memcpy'd PARENT entries: freeing them
// would drop the parent's tables and frames. clear them first.
static inline void clear_uncloned(uint64_t* dst, const uint64_t* src, int from) {
    for (int i = from; i < 512; i++)
        if ((src[i] & PTE_PRESENT) && (src[i] & PTE_USER) && dst[i] == src[i]) dst[i] = 0;
}
static inline bool table_all_clear(const uint64_t* t) {
    // every bit zero: a non-present entry with bits (a kmemx-compressed page)
    // still carries data and keeps the table.
    for (int i = 0; i < 512; i++) if (t[i]) return false;
    return true;
}

// [klsphase] fork address-space census: tables copied, of them with no present
// user entry, and leaves retained (counted always, read by [klsp99]).
static uint64_t g_clone_tables = 0, g_clone_empty = 0, g_clone_leaves = 0;
void KernelVMM::CloneStats(uint64_t* tables, uint64_t* empty, uint64_t* leaves) {
    if (tables) *tables = g_clone_tables;
    if (empty) *empty = g_clone_empty;
    if (leaves) *leaves = g_clone_leaves;
}

static uint64_t clone_user_tree(uint64_t table_phys, int level) {
    if (g_fork_skip_empty && table_all_clear(phys_to_virt(table_phys))) { g_clone_tables++; g_clone_empty++; return CLONE_EMPTY; }
    uint64_t new_table_phys = copy_table_page(table_phys);
    if (!new_table_phys) return 0;
    g_clone_tables++;
    bool any_user = false;

    uint64_t* src = phys_to_virt(table_phys);
    uint64_t* dst = phys_to_virt(new_table_phys);
    for (int index = 0; index < 512; index++) {
        uint64_t entry = src[index];
        if (!(entry & PTE_PRESENT) || !(entry & PTE_USER)) continue;
        any_user = true;

        if (level > 1) {
            if (entry & PTE_HUGE) {
                clear_uncloned(dst, src, index);
                free_user_tree(new_table_phys, level);
                return 0;
            }

            uint64_t cloned_child = clone_user_tree(entry_phys(entry), level - 1);
            if (cloned_child == CLONE_EMPTY) { dst[index] = 0; continue; }   // nothing below it
            if (!cloned_child) {
                // the copied entry still names the parent's table: free_user_tree
                // must not walk into it
                clear_uncloned(dst, src, index);
                free_user_tree(new_table_phys, level);
                return 0;
            }

            dst[index] = cloned_child | entry_flags(entry);
            tab_note_link(cloned_child);
            continue;
        }

        if (entry & PTE_HUGE) {
            clear_uncloned(dst, src, index);
            free_user_tree(new_table_phys, level);
            return 0;
        }

        uint64_t phys = entry_phys(entry);
        uint64_t flags = entry_flags(entry);
        PMM::RetainFrame(phys);
        g_clone_leaves++;
        if (flags & PTE_USER) ptw_event(PT_CLONE, phys, 0, table_phys, flags);

        // shared mappings stay shared and writable in both: posix fork
        // semantics for MAP_SHARED.
        if (flags & PTE_SHARED) {
            dst[index] = phys | flags;
            continue;
        }

        if (flags & PTE_WRITABLE) {
            flags &= ~PTE_WRITABLE;
            flags |= PTE_COW;
            src[index] = phys | flags;
        }

        dst[index] = phys | flags;
    }
    if (!any_user) g_clone_empty++;
    if (g_fork_skip_empty && table_all_clear(dst)) {   // every child was empty
        PMM::FreeFrame(new_table_phys);
        return CLONE_EMPTY;
    }

    return new_table_phys;
}

static uint64_t ensure_table_in_root(uint64_t* parent, uint16_t index, uint64_t flags,
                                     bool* out_new) {
    if (out_new) *out_new = false;
    uint64_t entry = parent[index];
    uint64_t required_flags = PTE_PRESENT | PTE_WRITABLE;
    if (flags & PTE_USER) required_flags |= PTE_USER;

    if (!(entry & PTE_PRESENT)) {
        uint64_t new_table = alloc_table_page();
        if (!new_table) return 0;
        parent[index] = new_table | required_flags;
        if (flags & PTE_USER) tab_note_link(new_table);
        if (out_new) *out_new = true;
        return new_table;
    }

    if (!(flags & PTE_USER)) {
        if (!(entry & PTE_WRITABLE)) {
            parent[index] |= PTE_WRITABLE;
        }
        return entry_phys(parent[index]);
    }

    if (entry & PTE_HUGE) return 0;

    if (!(entry & PTE_USER)) {
        uint64_t copied_table = copy_table_page(entry_phys(entry));
        if (!copied_table) return 0;

        parent[index] = copied_table | (entry_flags(entry) | PTE_USER | PTE_WRITABLE);
        tab_note_link(copied_table);
        if (out_new) *out_new = true;
        return copied_table;
    }

    if (!(entry & PTE_WRITABLE)) {
        parent[index] |= PTE_WRITABLE;
    }

    return entry_phys(parent[index]);
}

static bool map_page_in_root_ex(uint64_t root_phys, uint64_t virt_addr,
                                uint64_t phys_addr, uint64_t flags,
                                bool* out_demoted) {
    PtWalk _pw;
    virt_addr &= ~0xFFFULL;
    phys_addr &= ~0xFFFULL;
    if (out_demoted) *out_demoted = false;

    uint64_t* pml4 = phys_to_virt(root_phys);

    uint16_t p4i = pml4_index(virt_addr);
    bool vm_new = false;
    uint64_t pdpt_phys = ensure_table_in_root(pml4, p4i, flags, &vm_new);
    if (vm_new && (flags & PTE_USER)) KernelVMM::VmTableNote(virt_addr, 2);
    if (!pdpt_phys) return false;
    uint64_t* pdpt = phys_to_virt(pdpt_phys);

    uint16_t p3i = pdpt_index(virt_addr);
    if (pdpt[p3i] & PTE_HUGE) {
        SerialLogger::Log("VMM: WARNING - cannot map over 1GB huge page\r\n");
        return false;
    }
    uint64_t pd_phys = ensure_table_in_root(pdpt, p3i, flags, &vm_new);
    if (vm_new && (flags & PTE_USER)) KernelVMM::VmTableNote(virt_addr, 3);
    if (!pd_phys) return false;
    uint64_t* pd = phys_to_virt(pd_phys);

    uint16_t p2i = pd_index(virt_addr);
    if (pd[p2i] & PTE_HUGE) {
        uint64_t huge_base = pd[p2i] & ~0x1FFFFFULL;
        uint64_t huge_flags = pd[p2i] & 0xFFFULL;
        // always split the covering 2mb huge page down to 4kb before writing a leaf.
        // returning early discarded the requested flags, so mmio lost its cache bits and user
        // mappings stayed supervisor.
        uint64_t new_pt_phys = alloc_table_page();
        if (!new_pt_phys) return false;
        if (flags & PTE_USER) KernelVMM::VmTableNote(virt_addr, 4);
        uint64_t* new_pt = phys_to_virt(new_pt_phys);
        uint64_t leaf_flags = (huge_flags & ~PTE_HUGE) | PTE_PRESENT;
        for (int i = 0; i < 512; i++) {
            new_pt[i] = (huge_base + (uint64_t)i * PAGE_SIZE) | leaf_flags;
        }
        pd[p2i] = new_pt_phys | PTE_PRESENT | PTE_WRITABLE
                              | ((flags & PTE_USER) ? PTE_USER : 0);
        if (flags & PTE_USER) tab_note_link(new_pt_phys);
        if (out_demoted) *out_demoted = true;
    }
    uint64_t pt_phys = ensure_table_in_root(pd, p2i, flags, &vm_new);
    if (vm_new && (flags & PTE_USER)) KernelVMM::VmTableNote(virt_addr, 4);
    if (!pt_phys) return false;
    uint64_t* pt = phys_to_virt(pt_phys);

    uint16_t p1i = pt_index(virt_addr);
    // mapping over a kmemx-compressed leaf: the old page's bytes are in the
    // pool but the caller is replacing this va, so drop the engine's copy
    // now. otherwise a later fork/drain could restore stale bytes here.
    //
    if (g_kmemx_forget && !(pt[p1i] & PTE_PRESENT) &&
        (pt[p1i] & PTE_KMEMX_COMPRESSED)) {
        g_kmemx_forget(root_phys, virt_addr);
    }
    if (flags & PTE_USER)
        ptw_event(PT_LEAF, phys_addr, virt_addr, root_phys, flags);
    if ((flags & PTE_USER) && tab_is(phys_addr)) {
        audit_hit("map-table", virt_addr & ~0xFFFULL, phys_addr & ~0xFFFULL,
                  tab_links(phys_addr), (uint64_t)(uintptr_t)__builtin_return_address(0));
        KernelVMM::PtHistory(phys_addr);
        return false;   // a user leaf may never alias a live paging structure
    }
    pt[p1i] = phys_addr | PTE_PRESENT | flags;
    return true;
}

static bool map_page_in_root(uint64_t root_phys, uint64_t virt_addr,
                             uint64_t phys_addr, uint64_t flags) {
    return map_page_in_root_ex(root_phys, virt_addr, phys_addr, flags, nullptr);
}

// returns true when a PRESENT user (PTE_USER) frame was actually freed, so
// the callers can uncharge the cgroup memory ledger by exactly the pages that
// really went back to the pmm.
static bool unmap_page_in_root(uint64_t root_phys, uint64_t virt_addr, bool free_frame) {
    PtWalk _pw;
    virt_addr &= ~0xFFFULL;

    // hardened walk (see leaf_pte_nodemote): a stale/recycled root must not
    // deref a wild table pointer from an unmap issued with a racy root.
    uint64_t* pte = leaf_pte_nodemote(root_phys, virt_addr);
    if (!pte) return false;
    if (!(*pte & PTE_PRESENT)) {
        // a kmemx-compressed leaf is not-present but logically still owns a
        // pool blob. an unmap/discard drops the mapping, so the blob goes too;
        // do not decompress it back over a va the caller is retiring.
        if ((*pte & PTE_KMEMX_COMPRESSED) && g_kmemx_forget)
            g_kmemx_forget(root_phys, virt_addr);
        if (*pte & PTE_KMEMX_COMPRESSED) *pte = 0;
        return false;
    }

    // a leaf of the kernel in a program's address space (its view of ram, a device) is not the
    // program's to drop, and its table can be the kernel's own
    if (root_phys != KernelVMM::GetPML4() && !(*pte & PTE_USER)) return false;

    bool user_freed = false;
    if (free_frame) {
        // entry_phys: an NX leaf freed nothing with the old ~0xFFF mask (the
        // single-cpu munmap / madvise path).
        PMM::FreeFrame(entry_phys(*pte));
        user_freed = (*pte & PTE_USER) != 0;
    }
    *pte = 0;
    return user_freed;
}

// rewrite the protection bits of an existing 4kb leaf pte in place, keeping the
// mapped physical frame but swapping the flags for PTE_PRESENT|new_flags. walks
// the four levels exactly like unmap_page_in_root; if any level is missing, or
// the translation is served by a huge page, or the leaf isn't present, there is
// nothing to reprotect so we return false (the caller skips it).
static bool protect_page_in_root(uint64_t root_phys, uint64_t virt_addr,
                                 uint64_t new_flags, bool user_page, bool* tighter) {
    PtWalk _pw;
    virt_addr &= ~0xFFFULL;

    uint64_t* pml4 = phys_to_virt(root_phys);
    uint16_t p4i = pml4_index(virt_addr);
    if (!(pml4[p4i] & PTE_PRESENT)) return false;

    uint64_t* pdpt = phys_to_virt(entry_phys(pml4[p4i]));
    uint16_t p3i = pdpt_index(virt_addr);
    if (!(pdpt[p3i] & PTE_PRESENT) || (pdpt[p3i] & PTE_HUGE)) return false;

    uint64_t* pd = phys_to_virt(entry_phys(pdpt[p3i]));
    uint16_t p2i = pd_index(virt_addr);
    if (!(pd[p2i] & PTE_PRESENT) || (pd[p2i] & PTE_HUGE)) return false;

    uint64_t* pt = phys_to_virt(entry_phys(pd[p2i]));
    uint16_t p1i = pt_index(virt_addr);
    if (!(pt[p1i] & PTE_PRESENT)) {
        // a compressed leaf has no live pte to rewrite, but mprotect still has
        // to reach the page: hand the new bits to the engine's metadata so the
        // decompression fault restores them. report success so the caller does
        // not treat the page as unmapped.
        if ((pt[p1i] & PTE_KMEMX_COMPRESSED) && g_kmemx_prot) {
            g_kmemx_prot(root_phys, virt_addr, new_flags);
            if (tighter) *tighter = true;   // its own round comes only at the end of the scan
            return true;
        }
        return false;
    }

    // mprotect over a kernel leaf would hand that page to the program
    if (root_phys != KernelVMM::GetPML4() && !(pt[p1i] & PTE_USER)) return false;

    // keep the physical frame, replace every permission/attr bit except the
    // shared marker: mprotect on a MAP_SHARED view must not make the next fork
    // turn it copy-on-write.
    uint64_t phys = entry_phys(pt[p1i]);
    uint64_t keep = pt[p1i] & (PTE_SHARED | PTE_SHARED_RO);
    if (user_page && (new_flags & PTE_WRITABLE) && !((new_flags | keep) & PTE_SHARED) &&
        PMM::GetFrameRefCount(phys) > 1)
        new_flags = (new_flags & ~PTE_WRITABLE) | PTE_COW;
    if (new_flags & PTE_USER) ptw_event(PT_PROT, phys, virt_addr, root_phys, new_flags);
    if (tighter) {
        const uint64_t was = pt[p1i];
        if (((was & PTE_WRITABLE) && !(new_flags & PTE_WRITABLE)) || (!(was & PTE_NX) && (new_flags & PTE_NX)) ||
            ((was & PTE_USER) && !(new_flags & PTE_USER)) || ((was ^ new_flags) & (PTE_PCD | PTE_PWT))) *tighter = true;
    }
    pt[p1i] = phys | PTE_PRESENT | new_flags | keep;
    return true;
}

static uint64_t query_mapping_in_root(uint64_t root_phys, uint64_t virt_addr) {
    PtWalk _pw;
    // a hardened walk for the futex sweep. a stale root can point at freed table frames
    // whose garbage decodes to wild pointers, so the root and every table are first
    // bounded to real identity-mapped ram.
    uint64_t ram_top = PMM::GetPhysTop();
    if (!root_phys || (root_phys & 0xFFFULL) || root_phys >= ram_top) return 0;
    uint64_t* pml4 = phys_to_virt(root_phys);
    uint16_t p4i = pml4_index(virt_addr);
    if (!(pml4[p4i] & PTE_PRESENT)) return 0;

    uint64_t pdpt_phys = pml4[p4i] & ~0xFFFULL & 0x000FFFFFFFFFF000ULL;
    if (pdpt_phys >= ram_top) return 0;
    uint64_t* pdpt = phys_to_virt(pdpt_phys);
    uint16_t p3i = pdpt_index(virt_addr);
    if (!(pdpt[p3i] & PTE_PRESENT)) return 0;
    // mask to the 52-bit physical frame (bits 12-51), stripping the NX bit (63)
    // and any other high flag bits - otherwise an NX (rw data) page returns a
    // non-canonical "phys" and dereferencing it #GPs. exposed by the threading
    // path writing ptid/ctid to nx thread-stack pages via write_user_u32.
    if (pdpt[p3i] & PTE_HUGE) {
        return (pdpt[p3i] & 0x000FFFFFC0000000ULL) | (virt_addr & 0x3FFFFFFFULL);
    }

    uint64_t pd_phys = pdpt[p3i] & ~0xFFFULL & 0x000FFFFFFFFFF000ULL;
    if (pd_phys >= ram_top) return 0;
    uint64_t* pd = phys_to_virt(pd_phys);
    uint16_t p2i = pd_index(virt_addr);
    if (!(pd[p2i] & PTE_PRESENT)) return 0;
    if (pd[p2i] & PTE_HUGE) {
        return (pd[p2i] & 0x000FFFFFFFE00000ULL) | (virt_addr & 0x1FFFFFULL);
    }

    uint64_t pt_phys = pd[p2i] & ~0xFFFULL & 0x000FFFFFFFFFF000ULL;
    if (pt_phys >= ram_top) return 0;
    uint64_t* pt = phys_to_virt(pt_phys);
    uint16_t p1i = pt_index(virt_addr);
    if (!(pt[p1i] & PTE_PRESENT)) return 0;

    return (pt[p1i] & 0x000FFFFFFFFFF000ULL) | (virt_addr & 0xFFFULL);
}

static uint64_t query_page_flags_in_root(uint64_t root_phys, uint64_t virt_addr) {
    PtWalk _pw;
    // same hardening as query_mapping_in_root: never deref a table pointer
    // outside real ram (stale roots / recycled frames feed garbage here).
    uint64_t ram_top = PMM::GetPhysTop();
    if (!root_phys || (root_phys & 0xFFFULL) || root_phys >= ram_top) return 0;
    uint64_t* pml4 = phys_to_virt(root_phys);
    uint16_t p4i = pml4_index(virt_addr);
    if (!(pml4[p4i] & PTE_PRESENT)) return 0;

    uint64_t pdpt_phys = pml4[p4i] & ~0xFFFULL & 0x000FFFFFFFFFF000ULL;
    if (pdpt_phys >= ram_top) return 0;
    uint64_t* pdpt = phys_to_virt(pdpt_phys);
    uint16_t p3i = pdpt_index(virt_addr);
    if (!(pdpt[p3i] & PTE_PRESENT)) return 0;
    if (pdpt[p3i] & PTE_HUGE) {
        return pdpt[p3i] & (0xFFFULL | PTE_NX);
    }

    uint64_t pd_phys = pdpt[p3i] & ~0xFFFULL & 0x000FFFFFFFFFF000ULL;
    if (pd_phys >= ram_top) return 0;
    uint64_t* pd = phys_to_virt(pd_phys);
    uint16_t p2i = pd_index(virt_addr);
    if (!(pd[p2i] & PTE_PRESENT)) return 0;
    if (pd[p2i] & PTE_HUGE) {
        return pd[p2i] & (0xFFFULL | PTE_NX);
    }

    uint64_t pt_phys = pd[p2i] & ~0xFFFULL & 0x000FFFFFFFFFF000ULL;
    if (pt_phys >= ram_top) return 0;
    uint64_t* pt = phys_to_virt(pt_phys);
    uint16_t p1i = pt_index(virt_addr);
    if (!(pt[p1i] & PTE_PRESENT)) return 0;

    return pt[p1i] & (0xFFFULL | PTE_NX);
}

void KernelVMM::Init() {
    // read current cr3 - this is the pml4 set up by kurono_boot.asm
    pml4_phys = current_cr3();

    SerialLogger::Log("VMM: Initialized, PML4 at 0x");
    SerialLogger::LogHex(pml4_phys);
    SerialLogger::Log("\r\n");

    if (PMM::PtAudit()) {
        uint64_t frames = PMM::GetPhysTop() / PAGE_SIZE;
        uint64_t bytes  = frames * sizeof(uint16_t);
        g_tab = (uint16_t*)PMM::AllocBytes(bytes);
        if (g_tab) {
            g_tab_frames = frames;
            memset(g_tab, 0, bytes);
            PMM::SetFreeGuard(audit_free_guard);
            // the bulk-free guard stays uninstalled: it masked the double owner instead of
            // reporting it.
            SerialLogger::Log("[PTAUDIT] armed frames=");
            SerialLogger::LogDec((uint32_t)(frames > 0xFFFFFFFFull ? 0xFFFFFFFFu : frames));
            SerialLogger::Log(" kb=");
            SerialLogger::LogDec((uint32_t)(bytes >> 10));
            SerialLogger::Log("\r\n");
            if (PMM::PtTrace()) {
                uint64_t qbytes = frames * sizeof(uint32_t);
                g_leaf_seq = (uint32_t*)PMM::AllocBytes(qbytes);
                g_tab_seq  = (uint32_t*)PMM::AllocBytes(qbytes);
                g_quar_seq = (uint32_t*)PMM::AllocBytes(qbytes);
                g_quar_ra  = (uint32_t*)PMM::AllocBytes(qbytes);
                g_quar_live = (uint8_t*)PMM::AllocBytes(frames);
                if (g_leaf_seq && g_tab_seq && g_quar_seq && g_quar_ra && g_quar_live) {
                    memset(g_leaf_seq, 0, qbytes);
                    memset(g_tab_seq, 0, qbytes);
                    memset(g_quar_seq, 0, qbytes);
                    memset(g_quar_ra, 0, qbytes);
                    memset(g_quar_live, 0, frames);
                    SerialLogger::Log("[PTTRACE] armed per-frame history\r\n");
                } else {
                    g_leaf_seq = nullptr;
                    g_tab_seq = nullptr;
                    g_quar_seq = nullptr;
                    g_quar_ra = nullptr;
                    g_quar_live = nullptr;
                    SerialLogger::Log("[PTTRACE] arm FAILED\r\n");
                }
            }
        } else {
            SerialLogger::Log("[PTAUDIT] arm FAILED (no memory for the frame map)\r\n");
        }
    }
}

// map [0, pmm phys top) at DIRECT_BASE + phys with 2 mb pages. the tables are
// allocated with AllocFrame (physical frame numbers) and written through the
// identity map, which is still what phys_to_virt uses until the last line
// enables the direct map for the allocator.
bool KernelVMM::InitDirectMap() {
    if (!PMM::DirectMapRequested()) return false;
    uint64_t top = PMM::GetPhysTop();
    if (!top) return false;
    uint64_t* pml4 = phys_to_virt(pml4_phys);
    uint16_t idx = pml4_index(KERNEL_DIRECT_BASE);
    if (pml4[idx] & PTE_PRESENT) {
        SerialLogger::Log("VMM: direct map slot already in use, disabled\r\n");
        return false;
    }
    uint64_t pdpt_phys = PMM::AllocFrame();
    if (!pdpt_phys) { SerialLogger::Log("VMM: direct map pdpt alloc failed\r\n"); return false; }
    uint64_t* pdpt = phys_to_virt(pdpt_phys);
    for (int i = 0; i < 512; i++) pdpt[i] = 0;
    pml4[idx] = pdpt_phys | PTE_PRESENT | PTE_WRITABLE;

    uint64_t gbs = (top + ((1ULL << 30) - 1)) >> 30;
    if (gbs > 512) gbs = 512;
    for (uint64_t g = 0; g < gbs; g++) {
        uint64_t pd_phys = PMM::AllocFrame();
        if (!pd_phys) { SerialLogger::Log("VMM: direct map pd alloc failed\r\n"); return false; }
        uint64_t* pd = phys_to_virt(pd_phys);
        for (int j = 0; j < 512; j++) {
            uint64_t pa = (g << 30) + ((uint64_t)j << 21);
            pd[j] = (pa < top) ? (pa | 0x83ULL) : 0;
        }
        pdpt[g] = pd_phys | PTE_PRESENT | PTE_WRITABLE;
    }
    PMM::EnableDirectMap();
    SerialLogger::Log("VMM: direct map 0x");
    SerialLogger::LogHex64(KERNEL_DIRECT_BASE);
    SerialLogger::Log(" covers 0x");
    SerialLogger::LogHex64(top);
    SerialLogger::Log(" (");
    SerialLogger::LogDec((uint32_t)gbs);
    SerialLogger::Log(" x 1gb)\r\n");
    return true;
}

// with kurono.imgwin.guard=1, walk the kernel root over the image window and remove
// the identity leaf of every released frame. later address spaces see the holes. test only.
uint64_t KernelVMM::GuardImageWindowIdentity() {
    if (!PMM::DirectMapOn() || PMM::ImageWindowFullyReserved()) return 0;
    uint64_t hi = PMM::ImageWindowHi();
    // the window and the main-stack overlay, both inside pml4[0] (first 512 gb).
    const uint64_t rlo[2] = { 0x100000ULL, 0x3FA00000ULL };
    const uint64_t rhi[2] = { hi, 0x40200000ULL };
    uint64_t* pml4 = phys_to_virt(pml4_phys);
    if (!(pml4[0] & PTE_PRESENT) || (pml4[0] & PTE_HUGE)) return 0;
    uint64_t* pdpt = phys_to_virt(entry_phys(pml4[0]));
    uint64_t gone = 0;
    for (int r = 0; r < 2; r++)
    for (uint64_t base = rlo[r] & ~0x1FFFFFULL; base < rhi[r]; base += 0x200000ULL) {
        uint64_t pe = pdpt[pdpt_index(base)];
        if (!(pe & PTE_PRESENT) || (pe & PTE_HUGE)) continue;
        uint64_t* pd = phys_to_virt(entry_phys(pe));
        uint16_t i = pd_index(base);
        uint64_t e = pd[i];
        if (!(e & PTE_PRESENT)) continue;
        int released = 0;
        for (int k = 0; k < 512; k++)
            if (PMM::ImageWindowRamFrame(base + (uint64_t)k * PAGE_SIZE)) released++;
        if (released == 0) continue;
        if ((e & PTE_HUGE) && released == 512) { pd[i] = 0; gone += 512; continue; }
        uint64_t* pt;
        if (e & PTE_HUGE) {
            uint64_t ptp = alloc_table_page();
            if (!ptp) break;
            pt = phys_to_virt(ptp);
            uint64_t hb = e & ~0x1FFFFFULL, hf = (e & 0xFFFULL & ~PTE_HUGE) | PTE_PRESENT;
            for (int k = 0; k < 512; k++) pt[k] = (hb + (uint64_t)k * PAGE_SIZE) | hf | (e & PTE_NX);
            pd[i] = ptp | PTE_PRESENT | PTE_WRITABLE;
        } else {
            pt = phys_to_virt(entry_phys(e));
        }
        for (int k = 0; k < 512; k++) {
            uint64_t pa = base + (uint64_t)k * PAGE_SIZE;
            if (!PMM::ImageWindowRamFrame(pa)) continue;
            if ((pt[k] & PTE_PRESENT) && entry_phys(pt[k]) == pa) { pt[k] = 0; gone++; }
        }
    }
    FlushTLB();
    SMP::BroadcastTlbFlush();
    SerialLogger::Log("[imgwin] guard: identity view of ");
    SerialLogger::LogDec((uint32_t)gone);
    SerialLogger::Log(" released window/overlay frames removed from the kernel root\r\n");
    return gone;
}

// kurono.memcensus=1: registry of live user address spaces, so the census can
// tell which user frames no address space maps any more. lock-free slots; only
// filled while the census is on. created/destroyed counts are always kept.
static void as_reg_add(uint64_t root) {
    __atomic_add_fetch(&g_as_created, 1, __ATOMIC_RELAXED);
    if (!PMM::CensusOn() && !PMM::PtAudit()) return;
    for (int i = 0; i < AS_REG_MAX; i++) {
        uint64_t z = 0;
        if (__atomic_compare_exchange_n(&g_as_reg[i], &z, root, false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return;
    }
}
static void as_reg_del(uint64_t root) {
    __atomic_add_fetch(&g_as_destroyed, 1, __ATOMIC_RELAXED);
    if (!PMM::CensusOn() && !PMM::PtAudit()) return;
    for (int i = 0; i < AS_REG_MAX; i++) {
        uint64_t r = root;
        if (__atomic_compare_exchange_n(&g_as_reg[i], &r, 0, false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return;
    }
}
static void census_mark(uint8_t* bits, uint64_t nframes, uint64_t phys) {
    uint64_t f = phys / PAGE_SIZE;
    if (f < nframes) bits[f >> 3] |= (uint8_t)(1u << (f & 7));
}
// racy read-only walk of one user subtree (same shape as free_user_tree). every
// table pointer is bounded by ram top, so a table freed mid-walk reads garbage
// instead of faulting.
static void census_walk(uint64_t table_phys, int level, uint8_t* bits, uint64_t nframes,
                        uint64_t* leaves, uint64_t* tables) {
    PtWalk _pw;
    census_mark(bits, nframes, table_phys);
    (*tables)++;
    const uint64_t* t = phys_to_virt(table_phys);
    for (int i = 0; i < 512; i++) {
        uint64_t e = t[i];
        if (!(e & PTE_PRESENT) || !(e & PTE_USER) || (e & PTE_HUGE)) continue;
        uint64_t c = entry_phys(e);
        if (c / PAGE_SIZE >= nframes) continue;
        if (level > 1) census_walk(c, level - 1, bits, nframes, leaves, tables);
        else { census_mark(bits, nframes, c); (*leaves)++; }
    }
}
uint32_t KernelVMM::CensusMarkUser(uint8_t* bits, uint64_t nframes,
                                   uint64_t* leaves, uint64_t* tables,
                                   uint64_t* created, uint64_t* destroyed) {
    *leaves = 0; *tables = 0;
    *created = __atomic_load_n(&g_as_created, __ATOMIC_RELAXED);
    *destroyed = __atomic_load_n(&g_as_destroyed, __ATOMIC_RELAXED);
    uint32_t n = 0;
    for (int i = 0; i < AS_REG_MAX; i++) {
        uint64_t root = __atomic_load_n(&g_as_reg[i], __ATOMIC_RELAXED);
        if (!root || root / PAGE_SIZE >= nframes) continue;
        n++;
        census_mark(bits, nframes, root);
        (*tables)++;
        const uint64_t* pml4 = phys_to_virt(root);
        for (int k = 0; k < 512; k++) {
            uint64_t e = pml4[k];
            if (!(e & PTE_PRESENT) || !(e & PTE_USER)) continue;
            uint64_t c = entry_phys(e);
            if (c / PAGE_SIZE >= nframes) continue;
            census_walk(c, 3, bits, nframes, leaves, tables);
        }
    }
    return n;
}

// copy one level of a kernel page-table tree into fresh pmm frames. level 4 is
// the pml4, 1 is a leaf page table. huge entries and all leaves are copied
// verbatim; everything else is cloned one level down.
static uint64_t clone_kernel_table(uint64_t src_phys, int level) {
    uint64_t dst = alloc_table_page();
    if (!dst) return 0;
    const uint64_t* s = phys_to_virt(src_phys);
    uint64_t* d = phys_to_virt(dst);
    for (int i = 0; i < 512; i++) {
        uint64_t e = s[i];
        if (!(e & PTE_PRESENT) || level == 1 || (e & PTE_HUGE)) { d[i] = e; continue; }
        uint64_t child = clone_kernel_table(entry_phys(e), level - 1);
        if (!child) {
            SerialLogger::Log("VMM: kernel root copy ran out of frames\r\n");
            return 0;
        }
        d[i] = child | entry_flags(e);
    }
    return dst;
}

void KernelVMM::RelocateKernelRoot() {
    if (!pml4_phys) return;
    uint64_t old = pml4_phys;
    uint64_t fresh = clone_kernel_table(old, 4);
    if (!fresh) {
        SerialLogger::Log("VMM: kernel root relocation failed, keeping the boot tables\r\n");
        return;
    }
    pml4_phys = fresh;
    asm volatile("mov %0, %%cr3" : : "r"(fresh) : "memory");
    SerialLogger::Log("VMM: kernel root relocated to 0x");
    SerialLogger::LogHex(fresh);
    SerialLogger::Log(" (boot tables at 0x");
    SerialLogger::LogHex(old);
    SerialLogger::Log(")\r\n");
}

// the ap trampoline does `mov eax,[P_CR3]; mov cr3,eax` in 32-bit mode before
// entering long mode, so the root frame must be addressable with 32 bits. the
// boot tables always were; the relocated copy is not guaranteed to be. copy
// again with a below-4gb root frame (the table below it may stay anywhere).
uint64_t KernelVMM::EnsureRootBelow4GB() {
    if (!pml4_phys || (pml4_phys >> 32) == 0) return pml4_phys;
    uint64_t old = pml4_phys;
    uint64_t fresh = PMM::AllocContiguousBelow(1, 0x100000000ULL);
    if (!fresh) {
        SerialLogger::Log("VMM: no root frame below 4 gb for the AP trampoline\r\n");
        return old;
    }
    // copy the old root contents into the low frame, then deep-copy every
    // present child so the two roots share no tables (the old ones may live
    // above 4 gb, which is fine for the cpu but not for a later teardown).
    uint64_t* dst = phys_to_virt(fresh);
    const uint64_t* src = phys_to_virt(old);
    for (int i = 0; i < 512; i++) dst[i] = 0;
    for (int i = 0; i < 512; i++) {
        uint64_t e = src[i];
        if (!(e & PTE_PRESENT)) continue;
        if (e & PTE_HUGE) { dst[i] = e; continue; }
        uint64_t child = clone_kernel_table(entry_phys(e), 3);
        if (!child) {
            SerialLogger::Log("VMM: below-4gb root copy failed, keeping the old root\r\n");
            return old;
        }
        dst[i] = child | entry_flags(e);
    }
    pml4_phys = fresh;
    asm volatile("mov %0, %%cr3" : : "r"(fresh) : "memory");
    SerialLogger::Log("VMM: kernel root moved below 4 gb: 0x");
    SerialLogger::LogHex(fresh);
    SerialLogger::Log("\r\n");
    return fresh;
}

// live-table write-combining. pat entry 1 is pwt=1,pcd=0,pat=0; for a 2mb/1gb
// entry the pat bit is bit 12, for a 4kb leaf it is bit 7. creates a 2mb
// identity leaf in the live root when the range was not mapped (this replaces
// the old extra_pd path, which wrote the abandoned boot pdpt).
uint64_t KernelVMM::SetIdentityWriteCombining(uint64_t phys, size_t bytes) {
    if (!pml4_phys || bytes == 0) return 0;
    uint64_t start = phys & ~(uint64_t)0x1FFFFF;
    uint64_t end   = (phys + bytes + 0x1FFFFF) & ~(uint64_t)0x1FFFFF;
    if (end < start) return 0;
    uint64_t chunks = 0;
    uint64_t* pml4 = phys_to_virt(pml4_phys);
    for (uint64_t addr = start; addr < end; addr += 0x200000) {
        uint16_t p4i = pml4_index(addr);
        uint16_t p3i = pdpt_index(addr);
        uint16_t p2i = pd_index(addr);
        if (!(pml4[p4i] & PTE_PRESENT)) {
            uint64_t t = alloc_table_page();
            if (!t) break;
            pml4[p4i] = t | PTE_PRESENT | PTE_WRITABLE;
        }
        uint64_t* pdpt = phys_to_virt(entry_phys(pml4[p4i]));
        if (!(pdpt[p3i] & PTE_PRESENT)) {
            uint64_t t = alloc_table_page();
            if (!t) break;
            pdpt[p3i] = t | PTE_PRESENT | PTE_WRITABLE;
        }
        if (pdpt[p3i] & PTE_HUGE) {
            // 1 gib page covers this whole gb; one edit is enough
            pdpt[p3i] &= ~((1ULL << 4) | (1ULL << 12));
            pdpt[p3i] |=  (1ULL << 3);
            chunks += 1;
            addr = (addr & ~(uint64_t)((1ULL << 30) - 1)) + (1ULL << 30) - 0x200000;
            continue;
        }
        uint64_t* pd = phys_to_virt(entry_phys(pdpt[p3i]));
        uint64_t e = pd[p2i];
        if (!(e & PTE_PRESENT)) {
            pd[p2i] = (addr & ~(uint64_t)0x1FFFFF) | 0x83ULL | (1ULL << 3);
            chunks++;
            continue;
        }
        if (e & PTE_HUGE) {
            pd[p2i] = (e & ~((1ULL << 4) | (1ULL << 12))) | (1ULL << 3);
            chunks++;
            continue;
        }
        uint64_t* pt = phys_to_virt(entry_phys(e));
        for (int i = 0; i < 512; i++) {
            uint64_t le = pt[i];
            if (!(le & PTE_PRESENT)) continue;
            le &= ~((1ULL << 3) | (1ULL << 4) | (1ULL << 7));
            le |= (1ULL << 3);
            pt[i] = le;
        }
        chunks++;
    }
    asm volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
    // the framebuffer was written write-back before this (early boot text): write
    // those dirty lines back now, or a later eviction overwrites newer wc data;
    // and drop the old translation on every online cpu, not only this one.
    asm volatile("wbinvd" ::: "memory");
    SMP::BroadcastTlbFlush();
    asm volatile("sfence" ::: "memory");
    return chunks;
}

uint64_t KernelVMM::QueryRawEntry(uint64_t va, bool* huge) {
    if (huge) *huge = false;
    if (!pml4_phys) return 0;
    const uint64_t* pml4 = phys_to_virt(pml4_phys);
    uint64_t e = pml4[pml4_index(va)];
    if (!(e & PTE_PRESENT)) return 0;
    const uint64_t* pdpt = phys_to_virt(entry_phys(e));
    e = pdpt[pdpt_index(va)];
    if (!(e & PTE_PRESENT)) return 0;
    if (e & PTE_HUGE) { if (huge) *huge = true; return e; }
    const uint64_t* pd = phys_to_virt(entry_phys(e));
    e = pd[pd_index(va)];
    if (!(e & PTE_PRESENT)) return 0;
    if (e & PTE_HUGE) { if (huge) *huge = true; return e; }
    const uint64_t* pt = phys_to_virt(entry_phys(e));
    e = pt[pt_index(va)];
    if (!(e & PTE_PRESENT)) return 0;
    return e;
}

// see KernelVMM::AddressSpaceGen. a slot is claimed by a cas on root 0 -> R;
// lookups and removals scan the whole table (create/destroy are fork/exec rate,
// lookups are a supervisor's 5 ms poll).
struct AsGenSlot { volatile uint64_t root; volatile uint64_t gen; };
static const int AS_GEN_SLOTS = 1024;
static AsGenSlot g_as_gen[AS_GEN_SLOTS];
static volatile uint64_t g_as_gen_seq = 0;
static void as_gen_add(uint64_t root) {
    uint64_t gen = __atomic_add_fetch(&g_as_gen_seq, 1, __ATOMIC_ACQ_REL);
    for (int i = 0; i < AS_GEN_SLOTS; i++) {
        uint64_t expected = 0;
        if (__atomic_compare_exchange_n(&g_as_gen[i].root, &expected, root, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            __atomic_store_n(&g_as_gen[i].gen, gen, __ATOMIC_RELEASE);
            return;
        }
    }
    static volatile uint32_t s_full = 0;
    if (__atomic_fetch_add(&s_full, 1, __ATOMIC_RELAXED) == 0)
        SerialLogger::Log("[asgen] generation table full: recycled-root checks are off for new address spaces\r\n");
}
static void as_gen_del(uint64_t root) {
    for (int i = 0; i < AS_GEN_SLOTS; i++) {
        if (__atomic_load_n(&g_as_gen[i].root, __ATOMIC_ACQUIRE) != root) continue;
        __atomic_store_n(&g_as_gen[i].gen, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&g_as_gen[i].root, 0ULL, __ATOMIC_RELEASE);
    }
}
uint64_t KernelVMM::AddressSpaceGen(uint64_t root) {
    root &= ~0xFFFULL;
    if (!root) return 0;
    for (int i = 0; i < AS_GEN_SLOTS; i++) {
        if (__atomic_load_n(&g_as_gen[i].root, __ATOMIC_ACQUIRE) != root) continue;
        uint64_t g = __atomic_load_n(&g_as_gen[i].gen, __ATOMIC_ACQUIRE);
        if (g) return g;
    }
    return 0;
}

uint64_t KernelVMM::CreateAddressSpace() {
    uint64_t new_root = alloc_table_page();
    if (!new_root) return 0;
    as_reg_add(new_root);
    as_gen_add(new_root);

    uint64_t* src = phys_to_virt(pml4_phys);
    uint64_t* dst = phys_to_virt(new_root);
    for (int index = 0; index < 512; index++) {
        dst[index] = src[index];
        if ((src[index] & PTE_PRESENT) && !(src[index] & PTE_HUGE))
            tab_note_link(entry_phys(src[index]));
    }

    return new_root;
}

// test only. 1 (kurono.mmflush=broken): no flush and no proof, so a test that is worth something
// fails. 2 (kurono.mmflush=slowswitch): a cpu takes its time around the load of cr3, so a flush
// meets it in the middle of a switch much more often. 3 (kurono.mmflush=slowround): 3 ms between
// the unlock and the round. 4 (kurono.mmflush=slowfirst): the same, but not in a call that found
// the work done by another one.
int g_mm_flushtest = 0;
bool g_ftx_by_due = true;  // kurono.ftxdue=0: every sweep looks at every parked thread
bool g_pf_stale = true;    // kurono.pfstale=0, see HandlePageFault
int g_wpcopy_test = 0;         // test only, kurono.wpcopy=nomem: no free frame, =nospare: no spare one either; clock_getres then stores as it used to
bool g_wp_copy = true;     // kurono.wpcopy=0, see KernelStoreToReadOnly
bool g_mm_flushas = true;  // kurono.mmflush=all: munmap, mprotect, madvise and fixed mmap ask every cpu of the machine (old)
bool g_cow_flush = true;   // kurono.cowflush=0: a copied page is only flushed on the writer's own cpu (old)
uint64_t KernelVMM::CloneAddressSpace(uint64_t source_root_pml4) {
    if (!source_root_pml4) return 0;

    // fork demotes the parent's ptes to copy-on-write, so take the parent's mm lock as the
    // mm syscalls do. hold it across the shootdown, because that gap is the stale-writable window.
    bool mmh = (source_root_pml4 != pml4_phys) &&
               lsx::mm_lock_as(source_root_pml4);

    // fork copies present leaves. a kmemx-compressed leaf is not present, so
    // the child would see an empty page and lose the parent's contents. let
    // the engine fault every compressed page of this space back in first; if
    // it cannot (out of frames), refuse the fork rather than hand the child a
    // silently truncated address space.
    if (g_kmemx_preclone && !g_kmemx_preclone(source_root_pml4)) {
        SerialLogger::Log("[kmemx] fork refused: could not restore compressed pages\r\n");
        if (mmh) lsx::mm_unlock_as(source_root_pml4);
        return 0;
    }

    uint64_t new_root = CreateAddressSpace();
    if (!new_root) {
        if (mmh) lsx::mm_unlock_as(source_root_pml4);
        return 0;
    }

    uint64_t* src = phys_to_virt(source_root_pml4);
    uint64_t* dst = phys_to_virt(new_root);
    for (int index = 0; index < 512; index++) {
        uint64_t entry = src[index];
        if (!(entry & PTE_PRESENT) || !(entry & PTE_USER)) continue;

        uint64_t cloned_subtree = clone_user_tree(entry_phys(entry), 3);
        if (cloned_subtree == CLONE_EMPTY) continue;
        if (!cloned_subtree) {
            DestroyAddressSpace(new_root);
            // earlier slots already demoted parent ptes: flush them
            SMP::BroadcastTlbFlush();
            if (mmh) lsx::mm_unlock_as(source_root_pml4);
            return 0;
        }

        dst[index] = cloned_subtree | entry_flags(entry);
        tab_note_link(cloned_subtree);
    }

    if (source_root_pml4 == current_cr3()) {
        FlushTLB();
    }
    // flush the parent's tlb before dropping its mm lock. a sibling with a stale writable
    // entry could write the shared frame directly, so all cpus running the parent must answer.
    if (g_cow_flush) SMP::FlushSpace(source_root_pml4, 1000);
    else SMP::BroadcastTlbFlush();
    if (mmh) lsx::mm_unlock_as(source_root_pml4);

    return new_root;
}

// dead address-space roots still loaded on some cpu, freed once they are not.
// slot 0 = empty; claims and releases are single cas ops, so teardowns on
// several cpus never hand one root out twice.
static const int DEAD_ROOT_SLOTS = 64;
static volatile uint64_t g_dead_roots[DEAD_ROOT_SLOTS];
static volatile uint64_t g_dead_root_leaks = 0;
static void free_root_frame(uint64_t root) {
    uint32_t cpu = SMP::CpuIndex();
    if (cpu >= SMP_MAX_CPUS) cpu = 0;
    uint64_t prev = g_audit_ft[cpu];
    g_audit_ft[cpu] = root;
    PMM::FreeFrame(root);
    g_audit_ft[cpu] = prev;
}
static bool root_loaded_anywhere(uint64_t root) {
    root &= ~0xFFFULL;
    uint32_t n = SMP::CpuCount();
    if (n == 0) n = 1;
    for (uint32_t c = 0; c < n && c < SMP_MAX_CPUS; c++)
        if (__atomic_load_n(&g_cpu_cr3[c], __ATOMIC_ACQUIRE) == root) return true;
    return false;
}
static void defer_root(uint64_t root) {
    for (int i = 0; i < DEAD_ROOT_SLOTS; i++) {
        uint64_t expected = 0;
        if (__atomic_compare_exchange_n(&g_dead_roots[i], &expected, root, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    }
    uint64_t n = __atomic_add_fetch(&g_dead_root_leaks, 1, __ATOMIC_RELAXED);
    if (n <= 4) {
        SerialLogger::Log("[asdead] dead-root queue full, leaking root=0x");
        SerialLogger::LogHex64(root);
        SerialLogger::Log("\r\n");
    }
}
static void drain_dead_roots() {
    for (int i = 0; i < DEAD_ROOT_SLOTS; i++) {
        uint64_t r = __atomic_load_n(&g_dead_roots[i], __ATOMIC_ACQUIRE);
        if (!r || root_loaded_anywhere(r)) continue;
        if (__atomic_compare_exchange_n(&g_dead_roots[i], &r, 0ULL, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            free_root_frame(r);
    }
}

bool g_cc_noasfree = false;   // kurono.cc.noasfree=1: leak address spaces instead of freeing (a/b diagnostic)
// item 10: the linux layer's region-table extension chunks are keyed by address
// space; this tells it when one dies.
static void (*g_as_destroy_hook)(uint64_t root) = nullptr;
void KernelVMM::SetAddressSpaceDestroyHook(void (*hook)(uint64_t root)) { g_as_destroy_hook = hook; }
// the kld display bridge uses this to set its instance's as_dead fact before
// the pml4 (and with it the mapping refs) is freed.
static void (*g_as_destroy_hook2)(uint64_t root) = nullptr;
void KernelVMM::SetAddressSpaceDestroyHook2(void (*hook)(uint64_t root)) { g_as_destroy_hook2 = hook; }

static constexpr int      ROOT_DEAD_SLOT = 255;
static constexpr uint64_t ROOT_DEAD_MARK = 0xDEAD4B55524F4E00ULL;
void KernelVMM::DestroyAddressSpace(uint64_t root_pml4) {
    if (!root_pml4 || root_pml4 == pml4_phys) return;
    {   // [asdead] a cpu whose loaded cr3 is this root walks freed tables once
        // they recycle. log it (and who), the teardown itself is unchanged.
        static volatile uint32_t s_asdead = 0;
        uint32_t me = SMP::CpuIndex();
        for (uint32_t c = 0; c < SMP::CpuCount() && c < SMP_MAX_CPUS; c++) {
            if (g_cpu_cr3[c] != (root_pml4 & ~0xFFFULL)) continue;
            if (__atomic_fetch_add(&s_asdead, 1, __ATOMIC_RELAXED) >= 24) break;
            PerCpu* pcx = SMP::ByIndex(c);
            Process* cp = c == 0 ? Scheduler::current_process : (pcx ? __atomic_load_n(&pcx->current, __ATOMIC_ACQUIRE) : nullptr);
            SerialLogger::Log("[asdead] destroying root=0x"); SerialLogger::LogHex64(root_pml4);
            SerialLogger::Log(" still loaded on cpu"); SerialLogger::LogDec((int)c);
            SerialLogger::Log(c == me ? " (self)" : "");
            SerialLogger::Log(" cur=");
            if (cp) { SerialLogger::LogDec((int)cp->pid); SerialLogger::Log(" "); SerialLogger::Log(cp->name);
                      SerialLogger::Log(cp->is_kernel_proc ? " kproc" : " user"); }
            else SerialLogger::Log("none");
            SerialLogger::Log(" ra=0x"); SerialLogger::LogHex64((uint64_t)(uintptr_t)__builtin_return_address(0));
            SerialLogger::Log("\r\n");
        }
    }
    as_reg_del(root_pml4);
    as_gen_del(root_pml4 & ~0xFFFULL);
    if (g_as_destroy_hook) g_as_destroy_hook(root_pml4);
    if (g_as_destroy_hook2) g_as_destroy_hook2(root_pml4);
    if (g_cc_noasfree) return;

    if (g_tab) {
        uint64_t ra = (uint64_t)(uintptr_t)__builtin_return_address(0);
        if (!(tab_get(root_pml4) & TAB_FLAG))
            audit_hit("root-not-table", 0, root_pml4, 0, ra);
        const uint64_t* p4 = phys_to_virt(root_pml4);
        uint64_t top = PMM::GetPhysTop();
        for (int k = 0; k < 512; k++) {
            uint64_t e = p4[k];
            if (!(e & PTE_PRESENT) || (e & PTE_HUGE)) continue;
            uint64_t c = entry_phys(e);
            if (c >= top) {
                audit_hit("badroot", (uint64_t)k << 39, c, tab_links(c), ra);
                break;
            }
        }
    }

    uint64_t* pml4 = phys_to_virt(root_pml4);
    for (int index = 0; index < 512; index++) {
        uint64_t entry = pml4[index];
        if (!(entry & PTE_PRESENT) || !(entry & PTE_USER)) continue;
        free_user_tree(entry_phys(entry), 3);
        pml4[index] = 0;
    }
    pml4[ROOT_DEAD_SLOT] = ROOT_DEAD_MARK;   // see RootAlive

    // settle the cgroup memory ledger: everything this space still had
    // charged is uncharged in one shot, so a dying service unit's memcg
    // balance returns to zero.
    Cgroup::ReleaseAddressSpace(root_pml4);

    // a recycled root frame must not be reused while a cpu still has it in cr3, because
    // its next miss would walk whatever the frame became. it waits in a small queue until free.
    if (!PMM::DirectMapOn()) {
        free_root_frame(root_pml4);
    } else {
        drain_dead_roots();
        if (root_loaded_anywhere(root_pml4)) defer_root(root_pml4);
        else free_root_frame(root_pml4);
    }
}

uint64_t KernelVMM::GetPML4() {
    return pml4_phys;
}

uint64_t KernelVMM::GetCurrentAddressSpace() {
    return current_cr3();
}

// walk to the leaf PT entry for virt_addr in root_phys, demoting a covering
// 2mb huge page into a fresh 4kb page table first if necessary. returns a
// pointer to the leaf uint64_t pte (host-virtual, identity-mapped) or nullptr
// if the upper levels are absent / a 1gb huge page blocks the split.
static uint64_t* leaf_pte_demoting(uint64_t root_phys, uint64_t virt_addr,
                                   bool* out_demoted) {
    PtWalk _pw;
    if (out_demoted) *out_demoted = false;
    uint64_t* pml4 = phys_to_virt(root_phys);
    uint16_t p4i = pml4_index(virt_addr);
    if (!(pml4[p4i] & PTE_PRESENT)) return nullptr;

    uint64_t* pdpt = phys_to_virt(entry_phys(pml4[p4i]));
    uint16_t p3i = pdpt_index(virt_addr);
    if (!(pdpt[p3i] & PTE_PRESENT) || (pdpt[p3i] & PTE_HUGE)) return nullptr;

    uint64_t* pd = phys_to_virt(entry_phys(pdpt[p3i]));
    uint16_t p2i = pd_index(virt_addr);
    if (!(pd[p2i] & PTE_PRESENT)) return nullptr;

    if (pd[p2i] & PTE_HUGE) {
        // demote the 2mb huge page to 512 identity 4kb leaves so we can
        // surgically unmap individual frames.
        uint64_t huge_base  = pd[p2i] & ~0x1FFFFFULL;
        uint64_t huge_flags = pd[p2i] & 0xFFFULL;
        uint64_t new_pt_phys = alloc_table_page();
        if (!new_pt_phys) return nullptr;
        uint64_t* new_pt = phys_to_virt(new_pt_phys);
        uint64_t leaf_flags = (huge_flags & ~PTE_HUGE) | PTE_PRESENT;
        for (int i = 0; i < 512; i++) {
            new_pt[i] = (huge_base + (uint64_t)i * PAGE_SIZE) | leaf_flags;
        }
        pd[p2i] = new_pt_phys | PTE_PRESENT | PTE_WRITABLE;
        if (pd[p2i] & PTE_USER) tab_note_link(new_pt_phys);
        if (out_demoted) *out_demoted = true;
    }

    uint64_t* pt = phys_to_virt(entry_phys(pd[p2i]));
    return &pt[pt_index(virt_addr)];
}

bool KernelVMM::IsolateFrames(uint64_t phys_base, uint64_t count) {
    phys_base &= ~0xFFFULL;
    bool any_demoted = false;
    bool all_ok = true;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t va = phys_base + i * PAGE_SIZE;   // identity: va == pa
        bool demoted = false;
        uint64_t* pte = leaf_pte_demoting(pml4_phys, va, &demoted);
        any_demoted = any_demoted || demoted;
        if (!pte) { all_ok = false; continue; }
        *pte = 0;   // zero the leaf - frame is now unmapped in the main os
        // and its address in the direct map: the frames stayed readable and writable there
        if (!PMM::DirectMapOn()) continue;
        pte = leaf_pte_demoting(pml4_phys, (uint64_t)(uintptr_t)PMM::PhysToVirt(va), &demoted);
        any_demoted = any_demoted || demoted;
        if (!pte) { all_ok = false; continue; }
        *pte = 0;
        InvalidatePage((uint64_t)(uintptr_t)PMM::PhysToVirt(va));
    }
    // demoting a huge page invalidates 512 large-page translations; a full
    // flush is the safe way to drop any stale large-page tlb entries.
    if (any_demoted) FlushTLB();
    else {
        for (uint64_t i = 0; i < count; i++) InvalidatePage(phys_base + i * PAGE_SIZE);
    }
    SMP::BroadcastTlbFlush();   // the other cpus kept the old translations
    return all_ok;
}

bool KernelVMM::RevealFrames(uint64_t phys_base, uint64_t count, uint64_t flags) {
    phys_base &= ~0xFFFULL;
    bool ok = true;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t pa = phys_base + i * PAGE_SIZE;
        if (!MapPage(pa, pa, flags)) ok = false;   // identity remap
        if (PMM::DirectMapOn() && !MapPage((uint64_t)(uintptr_t)PMM::PhysToVirt(pa), pa, flags)) ok = false;
    }
    return ok;
}

// walk to the 4kb LEAF pte for virt_addr in root_phys WITHOUT demoting: a
// covering huge page (1gb or 2mb) returns nullptr, because kmemx only ages /
// compresses individual 4kb leaves and must never split a huge identity map.
// returns a host-virtual pointer to the leaf uint64_t, or nullptr.
static uint64_t* leaf_pte_nodemote(uint64_t root_phys, uint64_t virt_addr) {
    PtWalk _pw;
    // same hardening as query_mapping_in_root: the scanner walks address
    // spaces it only knows are live by a scheduler check, so a root or table
    // frame recycled between that check and this walk must read as "not a
    // leaf", never as a wild pointer deref.
    uint64_t ram_top = PMM::GetPhysTop();
    if (!root_phys || (root_phys & 0xFFFULL) || root_phys >= ram_top) return nullptr;
    uint64_t* pml4 = phys_to_virt(root_phys);
    uint16_t p4i = pml4_index(virt_addr);
    if (!(pml4[p4i] & PTE_PRESENT)) return nullptr;
    uint64_t pdpt_phys = entry_phys(pml4[p4i]);
    if (pdpt_phys >= ram_top) return nullptr;
    uint64_t* pdpt = phys_to_virt(pdpt_phys);
    uint16_t p3i = pdpt_index(virt_addr);
    if (!(pdpt[p3i] & PTE_PRESENT) || (pdpt[p3i] & PTE_HUGE)) return nullptr;
    uint64_t pd_phys = entry_phys(pdpt[p3i]);
    if (pd_phys >= ram_top) return nullptr;
    uint64_t* pd = phys_to_virt(pd_phys);
    uint16_t p2i = pd_index(virt_addr);
    if (!(pd[p2i] & PTE_PRESENT) || (pd[p2i] & PTE_HUGE)) return nullptr;
    uint64_t pt_phys = entry_phys(pd[p2i]);
    if (pt_phys >= ram_top) return nullptr;
    uint64_t* pt = phys_to_virt(pt_phys);
    return &pt[pt_index(virt_addr)];
}

int KernelVMM::KmemxAgeLeaf(uint64_t root_pml4, uint64_t virt_addr) {
    PtWalk _pw;   // the store below must stay inside the section
    uint64_t* pte = leaf_pte_nodemote(root_pml4, virt_addr & ~0xFFFULL);
    if (!pte || !(*pte & PTE_PRESENT)) return -1;
    uint64_t e = *pte;
    if (e & PTE_ACCESSED) {
        // touched recently: clear A so we can observe the NEXT interval, reset gen.
        e &= ~PTE_ACCESSED;
        e &= ~PTE_KMEMX_GEN_MASK;
        *pte = e;
        return 0;
    }
    // untouched this interval: bump the generation (saturating at 15).
    uint64_t gen = (e & PTE_KMEMX_GEN_MASK) >> PTE_KMEMX_GEN_SHIFT;
    if (gen < 15) gen++;
    e = (e & ~PTE_KMEMX_GEN_MASK) | (gen << PTE_KMEMX_GEN_SHIFT);
    *pte = e;
    return (int)gen;
}

int KernelVMM::KmemxGetGeneration(uint64_t root_pml4, uint64_t virt_addr) {
    PtWalk _pw;
    uint64_t* pte = leaf_pte_nodemote(root_pml4, virt_addr & ~0xFFFULL);
    if (!pte || !(*pte & PTE_PRESENT)) return -1;
    return (int)((*pte & PTE_KMEMX_GEN_MASK) >> PTE_KMEMX_GEN_SHIFT);
}

bool KernelVMM::KmemxIsLeafPresent(uint64_t root_pml4, uint64_t virt_addr) {
    PtWalk _pw;
    uint64_t* pte = leaf_pte_nodemote(root_pml4, virt_addr & ~0xFFFULL);
    return pte && (*pte & PTE_PRESENT);
}

bool KernelVMM::KmemxMarkCompressed(uint64_t root_pml4, uint64_t virt_addr,
                                    uint64_t* out_phys, uint64_t* out_flags) {
    PtWalk _pw;   // the marker store below must stay inside the section
    virt_addr &= ~0xFFFULL;
    uint64_t* pte = leaf_pte_nodemote(root_pml4, virt_addr);
    if (!pte || !(*pte & PTE_PRESENT)) return false;
    uint64_t e = *pte;
    if (out_phys)  *out_phys  = e & 0x000FFFFFFFFFF000ULL;
    // preserve the permission/attr bits the page had (writable/user/nx/pcd/pwt/
    // global) plus the copy-on-write marker: a fork child's private page is
    // read-only + COW, and restoring it read-only without COW turns the next
    // write into a protection fault instead of a copy.
    if (out_flags) *out_flags = e & (PTE_WRITABLE | PTE_USER | PTE_PWT | PTE_PCD |
                                     PTE_GLOBAL | PTE_NX | PTE_COW);
    // rewrite as NOT-present + the kmemx marker. the frame is the caller's to
    // free once the bytes are safely in the pool.
    *pte = PTE_KMEMX_COMPRESSED;
    PMM::MarkFrameMapped(e & 0x000FFFFFFFFFF000ULL, false);
    return true;
}

bool KernelVMM::KmemxIsCompressed(uint64_t root_pml4, uint64_t virt_addr) {
    PtWalk _pw;
    uint64_t* pte = leaf_pte_nodemote(root_pml4, virt_addr & ~0xFFFULL);
    // a compressed leaf is NOT-present but carries the marker.
    return pte && !(*pte & PTE_PRESENT) && (*pte & PTE_KMEMX_COMPRESSED);
}

bool KernelVMM::KmemxRestoreLeaf(uint64_t root_pml4, uint64_t virt_addr,
                                 uint64_t phys, uint64_t flags) {
    // the restore store must stay inside the RCU section: leaf_pte_nodemote's
    // own section ends when it returns, and the prune could free the table
    // between the walk and this store (safe only if the frame is not reused).
    //
    PtWalk _pw;
    virt_addr &= ~0xFFFULL;
    uint64_t* pte = leaf_pte_nodemote(root_pml4, virt_addr);
    if (!pte) return false;   // the leaf table must still exist (it does - only the leaf changed)
    // clear any stale generation/marker; install the fresh frame + perms.
    if (flags & PTE_USER) ptw_event(PT_KMEMX, phys, virt_addr, root_pml4, flags);
    *pte = (phys & 0x000FFFFFFFFFF000ULL) | PTE_PRESENT | (flags & (PTE_WRITABLE |
            PTE_USER | PTE_PWT | PTE_PCD | PTE_GLOBAL | PTE_NX | PTE_COW));
    PMM::MarkFrameMapped(phys & 0x000FFFFFFFFFF000ULL, true);
    if (root_pml4 == current_cr3()) InvalidatePage(virt_addr);
    return true;
}

bool KernelVMM::MapPage(uint64_t virt_addr, uint64_t phys_addr, uint64_t flags) {
    phys_addr = PMM::VirtToPhys(phys_addr);
    bool demoted = false;
    bool mapped = map_page_in_root_ex(pml4_phys, virt_addr, phys_addr, flags, &demoted);
    if (!mapped) return false;
    // demoting a 2MB huge page invalidates 512 4KB translations - a single
    // INVLPG can leave stale large-page TLB entries behind on some CPUs.
    if (demoted) FlushTLB();
    else         InvalidatePage(virt_addr);
    return true;
}

bool KernelVMM::MapPageInAddressSpace(uint64_t root_pml4, uint64_t virt_addr,
                                      uint64_t phys_addr, uint64_t flags) {
    // callers may pass a physical frame or a direct-map pointer for it.
    phys_addr = PMM::VirtToPhys(phys_addr);
    // a user page never belongs in the kernel half of a process root: the
    // walk would copy kernel-half tables into this root with the user bit
    // set. refuse it here so no caller can get it wrong. kurono maps no
    // vsyscall page, so nothing legitimate lands up there.
    if ((flags & PTE_USER) && root_pml4 != pml4_phys && virt_addr > USER_SPACE_TOP) {
        static uint32_t s_khalf = 0;
        if (s_khalf < 8) {
            s_khalf++;
            SerialLogger::Log("[usermap] refused user page in kernel half va=0x");
            SerialLogger::LogHex64(virt_addr & ~0xFFFULL);
            SerialLogger::Log("\r\n");
        }
        return false;
    }
    // cgroup memory.max: charge a user page before it lands. a failed charge
    // fails the map, which the mmap/demand-zero callers surface as OOM - the
    // enforcement linux delivers via memcg. kernel-root maps are exempt.
    bool charged = false;
    if ((flags & PTE_USER) && root_pml4 != pml4_phys &&
        user_va_shadows_managed_ram(virt_addr & ~0xFFFULL, PAGE_SIZE))
        return false;   // see user_va_shadows_managed_ram
    // when the demand window is released, a user page there must own the frame at its own
    // physical address, because the kernel reaches frames there through the identity map.
    // in reserved mode the window is still pinned.
    if ((flags & PTE_USER) && root_pml4 != pml4_phys &&
        PMM::IsInImageWindow(virt_addr & ~0xFFFULL) &&
        !PMM::ImageWindowFullyReserved() && !PMM::DirectMapOn() &&
        (phys_addr & ~0xFFFULL) != (virt_addr & ~0xFFFULL) &&
        !PMM::ImageSafePhys(virt_addr & ~0xFFFULL)) {
        static uint32_t s_winmap = 0;
        if (s_winmap < 16) {
            s_winmap++;
            SerialLogger::Log("[winmap] refused va=0x");
            SerialLogger::LogHex64(virt_addr & ~0xFFFULL);
            SerialLogger::Log(" phys=0x");
            SerialLogger::LogHex64(phys_addr & ~0xFFFULL);
            SerialLogger::Log("\r\n");
        }
        return false;
    }
    if ((flags & PTE_USER) && root_pml4 != pml4_phys) {
        if (!Cgroup::ChargeUserPages(root_pml4, current_cgroup_id(), PAGE_SIZE))
            return false;
        charged = true;
    }
    // replacing a present user leaf clears the old frame's mapped bit before the new frame's bit is set.
    uint64_t old_phys = (flags & PTE_USER)
        ? QueryMappingInAddressSpace(root_pml4, virt_addr & ~0xFFFULL) : 0;
    bool demoted = false;
    bool mapped = map_page_in_root_ex(root_pml4, virt_addr, phys_addr, flags, &demoted);
    if (!mapped) {
        if (charged) Cgroup::UnchargeUserPages(root_pml4, PAGE_SIZE);
        return false;
    }
    if (flags & PTE_USER) {
        if (old_phys) PMM::MarkFrameMapped(old_phys & ~0xFFFULL, false);
        PMM::MarkFrameMapped(phys_addr & ~0xFFFULL, true);
    }
    if (root_pml4 == current_cr3()) {
        if (demoted) FlushTLB();
        else         InvalidatePage(virt_addr);
    }
    return true;
}

void KernelVMM::UnmapPage(uint64_t virt_addr, bool free_frame) {
    unmap_page_in_root(pml4_phys, virt_addr, free_frame);
    InvalidatePage(virt_addr);
}

void KernelVMM::UnmapPageInAddressSpace(uint64_t root_pml4, uint64_t virt_addr,
                                        bool free_frame) {
    // clear the frame's mapped bit as its pte goes away. Read the old frame before the unmap, because
    // the leaf is gone after it.
    uint64_t old_phys = QueryMappingInAddressSpace(root_pml4, virt_addr & ~0xFFFULL);
    bool user_freed = unmap_page_in_root(root_pml4, virt_addr, free_frame);
    if (old_phys) PMM::MarkFrameMapped(old_phys & ~0xFFFULL, false);
    if (user_freed && root_pml4 != pml4_phys)
        Cgroup::UnchargeUserPages(root_pml4, PAGE_SIZE);   // memory.max ledger
    if (root_pml4 == current_cr3()) InvalidatePage(virt_addr);
}

bool KernelVMM::ProtectPageInAddressSpace(uint64_t root_pml4, uint64_t virt_addr,
                                          uint64_t new_flags, bool user_page, bool* tighter) {
    // leave the tlb to the caller: mprotect reprotects many pages in a loop and
    // flushes the whole touched range once, rather than per-page here.
    return protect_page_in_root(root_pml4, virt_addr, new_flags, user_page, tighter);
}

bool KernelVMM::SwapUserFrame(uint64_t root, uint64_t va, uint64_t was, uint64_t now, uint64_t flags) {
    PtWalk _pw;
    uint64_t* pte = leaf_pte_nodemote(root, va & ~0xFFFULL);
    if (!pte || !(*pte & PTE_PRESENT) || !(*pte & PTE_USER) || entry_phys(*pte) != was) return false;
    PMM::MarkFrameMapped(was, false);
    PMM::MarkFrameMapped(now, true);
    *pte = now | PTE_PRESENT | flags;
    return true;
}

bool g_pt_run = true;   // kurono.ptrun=0
static bool run_ok(uint64_t root, uint64_t va, uint64_t bytes) {
    return g_pt_run && !g_leaf_seq && !g_tab_frames && root && root != SMP::KernelCr3() && va >= PMM::IDENTITY_CEIL_BYTES &&
           va + bytes > va && va + bytes - 1 <= USER_SPACE_TOP;
}
// the leaf of va, and how many pages from va to the end of what this walk covers: a missing
// table ends the walk early and covers more.
static uint64_t* run_leaf(uint64_t root, uint64_t va, uint64_t* left) {
    const uint64_t top = PMM::GetPhysTop();
    uint64_t t = root;
    for (int sh = 39; sh > 12; sh -= 9) {
        const uint64_t e = phys_to_virt(t)[(va >> sh) & 511];
        *left = ((1ull << sh) - (va & ((1ull << sh) - 1))) >> 12;
        if (!(e & PTE_PRESENT)) return nullptr;
        if ((e & PTE_HUGE) || entry_phys(e) >= top) { *left = 0; return nullptr; }   // not ours to walk
        t = entry_phys(e);
    }
    return &phys_to_virt(t)[pt_index(va)];
}

uint32_t KernelVMM::MapUserRun(uint64_t root, uint64_t va, const uint64_t* phys, uint32_t n, uint64_t flags, uint64_t* old) {
    if (!n || !(flags & PTE_USER) || !run_ok(root, va, (uint64_t)n * PAGE_SIZE)) return 0;
    PtWalk _pw;
    uint64_t left = 0;
    uint64_t* pte = run_leaf(root, va, &left);
    if (!pte) return 0;                       // the first page makes the tables, the caller maps it alone
    if (n > left) n = (uint32_t)left;
    for (uint32_t i = 0; i < n; i++)          // a page that is packed away goes the long way too
        if (!(pte[i] & PTE_PRESENT) && pte[i]) { n = i; break; }
    if (!n || !Cgroup::ChargeUserPages(root, current_cgroup_id(), (uint64_t)n * PAGE_SIZE)) return 0;
    const bool here = root == current_cr3();
    for (uint32_t i = 0; i < n; i++) {
        const uint64_t was = pte[i];
        old[i] = 0;
        if (was & PTE_PRESENT) {
            if (was & PTE_USER) { old[i] = entry_phys(was); PMM::MarkFrameMapped(old[i], false); }
        }
        PMM::MarkFrameMapped(phys[i], true);
        pte[i] = phys[i] | PTE_PRESENT | flags;
        if (here && (was & PTE_PRESENT)) InvalidatePage(va + (uint64_t)i * PAGE_SIZE);
    }
    return n;
}

uint64_t KernelVMM::UnmapUserRun(uint64_t root, uint64_t va, uint32_t n, uint64_t* phys, uint32_t* got, uint32_t* packed) {
    *got = 0;
    if (!n || !run_ok(root, va, (uint64_t)n * PAGE_SIZE)) return 0;
    PtWalk _pw;
    uint64_t left = 0;
    uint64_t* pte = run_leaf(root, va, &left);
    if (!pte) return left;
    if (n > left) n = (uint32_t)left;
    const bool here = root == current_cr3();
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint64_t was = pte[i];
        if (!was) continue;
        if (!(was & PTE_PRESENT)) {
            // packed away by kmemx: the page belongs to the range as well, and its bytes must not come
            // back after madvise
            if (was & PTE_KMEMX_COMPRESSED) { if (g_kmemx_forget) g_kmemx_forget(root, va + (uint64_t)i * PAGE_SIZE); pte[i] = 0; ++*packed; }
            continue;
        }
        if (!(was & PTE_USER)) continue;   // the kernel's, see unmap_page_in_root
        pte[i] = 0;
        PMM::MarkFrameMapped(entry_phys(was), false);
        phys[k++] = entry_phys(was) | ((was & PTE_USER) ? 1 : 0);
        if (here && n <= 64) InvalidatePage(va + (uint64_t)i * PAGE_SIZE);
    }
    if (here && n > 64 && k) FlushTLB();
    *got = k;
    return n;
}

uint64_t KernelVMM::EmptyRun(uint64_t root, uint64_t va, bool* kernels) {
    PtWalk _pw;
    uint64_t t = root;
    *kernels = false;
    for (int sh = 39; sh > 12; sh -= 9) {
        const uint64_t e = phys_to_virt(t)[(va >> sh) & 511];
        const uint64_t left = ((1ull << sh) - (va & ((1ull << sh) - 1))) >> 12;
        if (!(e & PTE_PRESENT)) return left;
        if (sh < 39 && (e & PTE_HUGE)) { *kernels = !(e & PTE_USER); return *kernels ? left : 0; }
        t = entry_phys(e);
    }
    return 0;
}

int KernelVMM::AnyMapped(uint64_t root, uint64_t va, uint64_t n, uint64_t* at) {
    if (!n || n > (1ull << 36) || !run_ok(root, va, n * PAGE_SIZE)) return -1;
    PtWalk _pw;
    while (n) {
        uint64_t left = 0;
        const uint64_t* pte = run_leaf(root, va, &left);
        if (!left) { *at = va; return 1; }   // a large page of somebody
        if (left > n) left = n;
        if (pte) for (uint64_t i = 0; i < left; i++) if (pte[i] & (PTE_PRESENT | PTE_KMEMX_COMPRESSED)) { *at = va + i * PAGE_SIZE; return 1; }
        va += left * PAGE_SIZE; n -= left;
    }
    return 0;
}

uint64_t KernelVMM::ProtectUserRun(uint64_t root, uint64_t va, uint32_t n, uint64_t flags, uint64_t* hit, bool* tighter) {
    if (!n || !run_ok(root, va, (uint64_t)n * PAGE_SIZE)) return 0;
    PtWalk _pw;
    uint64_t left = 0;
    uint64_t* pte = run_leaf(root, va, &left);
    if (!pte) return left;
    if (n > left) n = (uint32_t)left;
    const bool here = root == current_cr3();
    for (uint32_t i = 0; i < n; i++) {
        const uint64_t was = pte[i];
        if (!was) continue;
        if (!(was & PTE_PRESENT)) {   // packed away: the long way knows how
            if (protect_page_in_root(root, va + (uint64_t)i * PAGE_SIZE, flags, true, tighter)) ++*hit;
            continue;
        }
        if (!(was & PTE_USER)) continue;   // the kernel's, see protect_page_in_root
        const uint64_t keep = was & (PTE_SHARED | PTE_SHARED_RO);
        uint64_t f = flags;
        if ((f & PTE_WRITABLE) && !((f | keep) & PTE_SHARED) && PMM::GetFrameRefCount(entry_phys(was)) > 1) f = (f & ~PTE_WRITABLE) | PTE_COW;
        if (((was & PTE_WRITABLE) && !(f & PTE_WRITABLE)) || (!(was & PTE_NX) && (f & PTE_NX)) ||
            ((was & PTE_USER) && !(f & PTE_USER)) || ((was ^ f) & (PTE_PCD | PTE_PWT))) *tighter = true;
        pte[i] = entry_phys(was) | PTE_PRESENT | f | keep;
        if (here && n <= 64) InvalidatePage(va + (uint64_t)i * PAGE_SIZE);
        ++*hit;
    }
    if (here && n > 64) FlushTLB();
    return n;
}

// invalidate a contiguous virtual range. for small ranges (< 32 pages) we
// issue per-page INVLPG which is cheaper than a full CR3 reload; otherwise
// fall back to a full TLB flush which avoids 4096 INVLPG instructions.
static void invalidate_range_if_current(uint64_t root, uint64_t virt_base,
                                        uint64_t pages) {
    if (root != current_cr3()) return;
    if (pages == 0) return;
    if (pages > 32) {
        KernelVMM::FlushTLB();
        return;
    }
    for (uint64_t i = 0; i < pages; i++) {
        KernelVMM::InvalidatePage(virt_base + i * PAGE_SIZE);
    }
}

bool KernelVMM::MapRange(uint64_t virt_base, uint64_t phys_base,
                         uint64_t bytes, uint64_t flags) {
    return MapRangeInAddressSpace(pml4_phys, virt_base, PMM::VirtToPhys(phys_base), bytes, flags);
}

bool KernelVMM::MapRangeInAddressSpace(uint64_t root_pml4, uint64_t virt_base,
                                       uint64_t phys_base, uint64_t bytes,
                                       uint64_t flags) {
    if (!bytes) return true;
    virt_base &= ~0xFFFULL;
    phys_base = PMM::VirtToPhys(phys_base & ~0xFFFULL);
    uint64_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    // overflow guard
    if (pages > (1ULL << 40)) return false;

    // cgroup memory.max: charge the whole user range up front (one ledger
    // round-trip) and refund it wholesale if the map fails part-way.
    bool charged = false;
    if ((flags & PTE_USER) && root_pml4 != pml4_phys &&
        user_va_shadows_managed_ram(virt_base, pages * PAGE_SIZE))
        return false;   // see user_va_shadows_managed_ram
    if ((flags & PTE_USER) && root_pml4 != pml4_phys &&
        PMM::IsInImageWindow(virt_base) && !PMM::ImageWindowFullyReserved() &&
        !PMM::DirectMapOn() && phys_base != virt_base) {
        // demand mode: a non-identity view inside the window is only legal when
        // every page shadows one of the fixed resident kernel ranges.
        for (uint64_t i = 0; i < pages; i++) {
            uint64_t va = virt_base + i * PAGE_SIZE;
            if (PMM::IsInImageWindow(va) && !PMM::ImageSafePhys(va)) return false;
        }
    }
    if ((flags & PTE_USER) && root_pml4 != pml4_phys) {
        if (!Cgroup::ChargeUserPages(root_pml4, current_cgroup_id(),
                                     pages * PAGE_SIZE))
            return false;
        charged = true;
    }

    for (uint64_t i = 0; i < pages; i++) {
        if (!map_page_in_root(root_pml4, virt_base + i * PAGE_SIZE,
                              phys_base + i * PAGE_SIZE, flags)) {
            // rollback prior mappings to avoid leaks
            for (uint64_t j = 0; j < i; j++) {
                unmap_page_in_root(root_pml4, virt_base + j * PAGE_SIZE, false);
            }
            invalidate_range_if_current(root_pml4, virt_base, i);
            if (charged) Cgroup::UnchargeUserPages(root_pml4, pages * PAGE_SIZE);
            return false;
        }
    }
    invalidate_range_if_current(root_pml4, virt_base, pages);
    return true;
}

void KernelVMM::UnmapRange(uint64_t virt_base, uint64_t bytes, bool free_frames) {
    UnmapRangeInAddressSpace(pml4_phys, virt_base, bytes, free_frames);
}

void KernelVMM::UnmapRangeInAddressSpace(uint64_t root_pml4, uint64_t virt_base,
                                         uint64_t bytes, bool free_frames) {
    if (!bytes) return;
    virt_base &= ~0xFFFULL;
    uint64_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    if (pages > (1ULL << 40)) return;
    uint64_t user_freed_pages = 0;
    for (uint64_t i = 0; i < pages; i++) {
        if (unmap_page_in_root(root_pml4, virt_base + i * PAGE_SIZE, free_frames))
            user_freed_pages++;
    }
    // one ledger uncharge for the whole range (one lock take, not per page)
    if (user_freed_pages && root_pml4 != pml4_phys)
        Cgroup::UnchargeUserPages(root_pml4, user_freed_pages * PAGE_SIZE);
    invalidate_range_if_current(root_pml4, virt_base, pages);
}

// unlink the page tables in a range that just became empty, bottom-up and only through
// user chains. only tables whose entries are all zero are removed, and the frames go
// to quarantine.
int KernelVMM::UnlinkEmptyTablesInAddressSpace(uint64_t root_pml4, uint64_t start,
                                               uint64_t end, uint64_t* out, int cap) {
    if (!out || cap <= 0 || !root_pml4 || root_pml4 == pml4_phys) return 0;
    start &= ~(uint64_t)(PAGE_SIZE - 1);
    end = (end + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    if (start >= end) return 0;
    uint64_t ram_top = PMM::GetPhysTop();
    if ((root_pml4 & 0xFFFULL) || root_pml4 >= ram_top) return 0;
    uint64_t* pml4 = phys_to_virt(root_pml4);
    // this cpu skips the shootdown, so a non-leaf change needs a local cr3 reload before
    // frames can be reused. invalidating the leaves does not drop a cached paging-structure entry.
    bool cur = (root_pml4 == current_cr3());
    int n = 0;
    struct Trip { uint16_t p4, p3, p2; };
    Trip pds[64]; int npd = 0;
    Trip p3s[64]; int np3 = 0;
    constexpr uint64_t MAX_GROUPS = 4096;   // 8 GiB of va per call; the rest next munmap
    uint64_t first = start >> 21, last = (end - 1) >> 21;
    if (last - first + 1 > MAX_GROUPS) last = first + MAX_GROUPS - 1;

    // pass 1: empty leaf tables.
    for (uint64_t grp = first; grp <= last && n < cap; grp++) {
        uint64_t va = grp << 21;
        uint16_t p4i = pml4_index(va), p3i = pdpt_index(va), p2i = pd_index(va);
        if (p4i >= 256) continue;   // user half only: 256+ is the shared kernel root
        uint64_t e4 = pml4[p4i];
        if (!(e4 & PTE_PRESENT) || !(e4 & PTE_USER) || (e4 & PTE_HUGE)) continue;
        uint64_t pdpt_phys = entry_phys(e4);
        if (pdpt_phys >= ram_top) continue;
        uint64_t* pdpt = phys_to_virt(pdpt_phys);
        uint64_t e3 = pdpt[p3i];
        if (!(e3 & PTE_PRESENT) || !(e3 & PTE_USER) || (e3 & PTE_HUGE)) continue;
        uint64_t pd_phys = entry_phys(e3);
        if (pd_phys >= ram_top) continue;
        uint64_t* pd = phys_to_virt(pd_phys);
        uint64_t e2 = pd[p2i];
        if (!(e2 & PTE_PRESENT) || !(e2 & PTE_USER) || (e2 & PTE_HUGE)) continue;
        uint64_t pt_phys = entry_phys(e2);
        if (pt_phys >= ram_top) continue;
        if (!table_all_clear(phys_to_virt(pt_phys))) continue;
        if (PMM::PtAudit() && tab_links(pt_phys) > 1) {
            audit_hit("ptfree-linked", va, pt_phys, tab_links(pt_phys),
                      (uint64_t)(uintptr_t)__builtin_return_address(0));
            continue;
        }
        pd[p2i] = 0;
        tab_note_free(pt_phys);
        out[n++] = pt_phys;
        bool dup = false;
        for (int k = 0; k < npd; k++)
            if (pds[k].p4 == p4i && pds[k].p3 == p3i && pds[k].p2 == p2i) { dup = true; break; }
        if (!dup && npd < 64) { pds[npd].p4 = p4i; pds[npd].p3 = p3i; pds[npd].p2 = p2i; npd++; }
    }
    // pass 2: PDs whose every entry is now zero.
    for (int k = 0; k < npd && n < cap; k++) {
        uint16_t p4i = pds[k].p4, p3i = pds[k].p3, p2i = pds[k].p2;
        if (p4i >= 256) continue;   // user half only
        uint64_t e4 = pml4[p4i];
        if (!(e4 & PTE_PRESENT) || !(e4 & PTE_USER) || (e4 & PTE_HUGE)) continue;
        uint64_t pdpt_phys = entry_phys(e4);
        if (pdpt_phys >= ram_top) continue;
        uint64_t* pdpt = phys_to_virt(pdpt_phys);
        uint64_t e3 = pdpt[p3i];
        if (!(e3 & PTE_PRESENT) || !(e3 & PTE_USER) || (e3 & PTE_HUGE)) continue;
        uint64_t pd_phys = entry_phys(e3);
        if (pd_phys >= ram_top) continue;
        uint64_t* pd = phys_to_virt(pd_phys);
        // !HUGE at this level too (a 2MB leaf entry is non-zero, so it also
        // keeps the PD below); a linked PT we did not free keeps it too.
        if (pd[p2i]) continue;
        if (!table_all_clear(pd)) continue;
        if (PMM::PtAudit() && tab_links(pd_phys) > 1) {
            audit_hit("ptfree-linked", (uint64_t)p4i << 39, pd_phys, tab_links(pd_phys),
                      (uint64_t)(uintptr_t)__builtin_return_address(0));
            continue;
        }
        pdpt[p3i] = 0;
        tab_note_free(pd_phys);
        out[n++] = pd_phys;
        bool dup = false;
        for (int j = 0; j < np3; j++)
            if (p3s[j].p4 == p4i && p3s[j].p3 == p3i) { dup = true; break; }
        if (!dup && np3 < 64) { p3s[np3].p4 = p4i; p3s[np3].p3 = p3i; p3s[np3].p2 = 0; np3++; }
    }
    // pass 3: PDPTs whose every entry is now zero.
    for (int k = 0; k < np3 && n < cap; k++) {
        uint16_t p4i = p3s[k].p4, p3i = p3s[k].p3;
        if (p4i >= 256) continue;   // user half only
        uint64_t e4 = pml4[p4i];
        if (!(e4 & PTE_PRESENT) || !(e4 & PTE_USER) || (e4 & PTE_HUGE)) continue;
        uint64_t pdpt_phys = entry_phys(e4);
        if (pdpt_phys >= ram_top) continue;
        uint64_t* pdpt = phys_to_virt(pdpt_phys);
        if (pdpt[p3i]) continue;
        if (!table_all_clear(pdpt)) continue;
        if (PMM::PtAudit() && tab_links(pdpt_phys) > 1) {
            audit_hit("ptfree-linked", (uint64_t)p4i << 39, pdpt_phys, tab_links(pdpt_phys),
                      (uint64_t)(uintptr_t)__builtin_return_address(0));
            continue;
        }
        pml4[p4i] = 0;
        tab_note_free(pdpt_phys);
        out[n++] = pdpt_phys;
    }
    if (cur && n) FlushTLB();   // drop this cpu's PSC entries for the unlinked tables
    return n;
}

uint64_t KernelVMM::QueryMapping(uint64_t virt_addr) {
    return query_mapping_in_root(pml4_phys, virt_addr);
}

// [pfloop] diagnostics: the four paging entries for va in root, read once through
// the identity map as the current cr3 sees it and once with the kernel root loaded
// (no user overlay can shadow a table frame there). a difference means the kernel's
// view of a table frame is not the physical page the cpu walks. caller holds kls,
// interrupts off.
static void walk_log_once(uint64_t root, uint64_t va) {
    uint64_t ram_top = PMM::GetPhysTop();
    uint64_t t = root;
    static const char* nm[4] = { " l4=", " l3=", " l2=", " l1=" };
    int sh[4] = { 39, 30, 21, 12 };
    for (int lv = 0; lv < 4; lv++) {
        if (!t || t >= ram_top) { SerialLogger::Log(" (stop)"); return; }
        uint64_t e = phys_to_virt(t)[(va >> sh[lv]) & 0x1FF];
        SerialLogger::Log(nm[lv]); SerialLogger::LogHex64(e);
        if (!(e & PTE_PRESENT)) return;
        if (lv > 0 && lv < 3 && (e & PTE_HUGE)) { SerialLogger::Log(" (huge)"); return; }
        t = e & 0x000FFFFFFFFFF000ULL;
    }
}
void KernelVMM::DebugWalkDump(uint64_t root, uint64_t va) {
    uint64_t cr3 = current_cr3();
    SerialLogger::Log("[pfloop] walk cr3=0x"); SerialLogger::LogHex64(cr3);
    SerialLogger::Log(" root=0x"); SerialLogger::LogHex64(root);
    SerialLogger::Log(" cur:"); walk_log_once(root, va);
    SerialLogger::Log("\r\n[pfloop] walk kroot:");
    asm volatile("mov %0, %%cr3" : : "r"(pml4_phys) : "memory");
    walk_log_once(root, va);
    // the tree the cpu itself walks: its cr3, read under the kernel root. it
    // differs from the lines above only when cr3 is not the task's root.
    SerialLogger::Log("\r\n[pfloop] walk hw(cr3) kroot:");
    walk_log_once(cr3, va);
    asm volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
    SerialLogger::Log("\r\n");
}

uint64_t KernelVMM::QueryMappingInAddressSpace(uint64_t root_pml4, uint64_t virt_addr) {
    return query_mapping_in_root(root_pml4, virt_addr);
}

uint64_t KernelVMM::QueryPageFlags(uint64_t virt_addr) {
    return query_page_flags_in_root(pml4_phys, virt_addr);
}

void KernelVMM::RawWalk(uint64_t root_pml4, uint64_t virt_addr, uint64_t out[4]) {
    PtWalk _pw;
    out[0] = out[1] = out[2] = out[3] = 0;
    uint64_t ram_top = PMM::GetPhysTop();
    if (!root_pml4 || (root_pml4 & 0xFFFULL) || root_pml4 >= ram_top) return;
    uint64_t e = phys_to_virt(root_pml4)[pml4_index(virt_addr)];
    out[0] = e;
    if (!(e & PTE_PRESENT) || entry_phys(e) >= ram_top) return;
    e = phys_to_virt(entry_phys(e))[pdpt_index(virt_addr)];
    out[1] = e;
    if (!(e & PTE_PRESENT) || (e & PTE_HUGE) || entry_phys(e) >= ram_top) return;
    e = phys_to_virt(entry_phys(e))[pd_index(virt_addr)];
    out[2] = e;
    if (!(e & PTE_PRESENT) || (e & PTE_HUGE) || entry_phys(e) >= ram_top) return;
    out[3] = phys_to_virt(entry_phys(e))[pt_index(virt_addr)];
}

uint64_t KernelVMM::QueryPageFlagsInAddressSpace(uint64_t root_pml4, uint64_t virt_addr) {
    return query_page_flags_in_root(root_pml4, virt_addr);
}

// [asdead] the root each cpu last loaded (ActivateAddressSpace and the kernel
// root loads), so a teardown can tell whether some cpu still runs on the
// tables it is about to free. NOT just a diagnostic: DestroyAddressSpace defers
// freeing a root still recorded here. recorded after the mov on purpose: the
// root a cpu is leaving stays visible until the new one is live.
void KernelVMM::NoteCr3(uint64_t root) {
    uint32_t c = SMP::CpuIndex();
    if (c < SMP_MAX_CPUS) { g_cpu_cr3[c] = root & ~0xFFFULL; g_cpu_cr3_next[c] = root & ~0xFFFULL; }
}
// a freed root keeps this mark in a user slot (present bit clear) until its frame
// is used again; a frame used for something else has no kernel half. loading such
// a root would triple fault with nothing in the log.
bool KernelVMM::RootAlive(uint64_t root) {
    root &= ~0xFFFULL;
    if (!root || root >= PMM::GetPhysTop()) return false;
    const uint64_t* p = phys_to_virt(root);
    const int k = pml4_index((uint64_t)(uintptr_t)&KernelVMM::pml4_phys);
    return p[ROOT_DEAD_SLOT] != ROOT_DEAD_MARK && (p[k] & PTE_PRESENT) && entry_phys(p[k]) == entry_phys(phys_to_virt(pml4_phys)[k]);
}
// may cpu c hold translations of this root? the new root is noted before it is loaded and the old
// one stays noted until then, so a cpu that is not named here loads cr3 after this read and walks
// the tables as they are now. the caller changed its pte and fenced before asking.
bool KernelVMM::CpuMayRun(uint32_t c, uint64_t root) {
    root &= ~0xFFFULL;
    return c < SMP_MAX_CPUS && (__atomic_load_n(&g_cpu_cr3[c], __ATOMIC_SEQ_CST) == root ||
                                __atomic_load_n(&g_cpu_cr3_next[c], __ATOMIC_SEQ_CST) == root);
}
void KernelVMM::ActivateAddressSpace(uint64_t root_pml4) {
    if (!root_pml4) return;
    if (g_dead_guard && __builtin_expect(!RootAlive(root_pml4), 0)) {
        Process* t = Scheduler::GetCurrentProcess();
        KernelPanic::KeBugCheckEx(StopCode::SCHEDULER_FAULT, root_pml4, t ? t->pid : 0, t ? (uint64_t)t->state : 0,
                                  (uint64_t)(uintptr_t)__builtin_return_address(0), "a cpu was told to load the page tables of a finished program", __FILE__, (uint32_t)__LINE__);
    }
    { uint32_t c = SMP::CpuIndex(); if (c < SMP_MAX_CPUS) __atomic_store_n(&g_cpu_cr3_next[c], root_pml4 & ~0xFFFULL, __ATOMIC_SEQ_CST); }   // before the load, see CpuMayRun
    if (__builtin_expect(g_mm_flushtest == 2, 0)) for (int i = 0; i < 100; i++) asm volatile("pause");
    asm volatile("mov %0, %%cr3" : : "r"(root_pml4) : "memory");
    if (__builtin_expect(g_mm_flushtest == 2, 0)) for (int i = 0; i < 100; i++) asm volatile("pause");
    NoteCr3(root_pml4);
}

void KernelVMM::InvalidatePage(uint64_t virt_addr) {
    asm volatile("invlpg (%0)" : : "r"(virt_addr) : "memory");
}

void KernelVMM::FlushTLB() {
    asm volatile(
        "mov %%cr3, %%rax\n"
        "mov %%rax, %%cr3\n"
        ::: "rax", "memory"
    );
}
