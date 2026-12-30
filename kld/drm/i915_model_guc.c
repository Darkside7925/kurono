// the model continues past guc load with ring handling, tlb invalidation and
// scheduling. an engine walks the ggtt and follows batches, skipping 3d and media.

#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/string.h>
#include "kimpl/lx_kshim.h"
#include "drm/i915_model.h"

u32 i915m_peek(unsigned long off);
u64 i915m_peek64(unsigned long off);
void i915m_poke(unsigned long off, u32 v);
extern int lx_irq_inject(unsigned int irq);
extern unsigned int lx_pci_own_irq(void);
extern void *lx_bus_to_va(unsigned long long bus);   // lx_dma.c

#define GSM_OFF 0x800000ul
#define MEDIA   0x380000ul
#define NCTX    65535                              // GUC_MAX_CONTEXT_ID

static int g_thread;
static volatile unsigned int g_wake;        // the guc thread waits on this
static unsigned long g_faults, g_batches, g_cmds, g_irqs, g_unknown;

static void note(const char *fmt, unsigned long a, unsigned long b)
{
    static int n;
    char line[160];
    if (n++ > 60)
        return;
    snprintf(line, sizeof(line), fmt, a, b);
    lx_log(line);
}

// memory as the gpu sees it
static void *gg(u64 g)
{
    u64 pte = (g >> 32) ? 0 : i915m_peek64(GSM_OFF + (unsigned long)(g >> 12) * 8);
    void *va = (pte & 1) ? lx_bus_to_va(pte & 0x00003ffffffff000ull) : NULL;
    if (!va) {
        g_faults++;
        note("[i915m] engine: ggtt address 0x%lx is not mapped (entry 0x%lx)\n", (unsigned long)g, (unsigned long)pte);
        return NULL;
    }
    return (u8 *)va + (g & 0xfff);
}

static void *pp(u64 pml4, u64 a)
{
    u64 e = pml4;
    for (int sh = 39; sh >= 12; sh -= 9) {
        const u64 *t = lx_bus_to_va(e & 0x0000fffffffff000ull);
        if (!t)
            goto bad;
        e = READ_ONCE(t[(a >> sh) & 511]);
        if (!(e & 1))
            goto bad;
        if (sh == 21 && (e & (1u << 7))) {
            void *va = lx_bus_to_va((e & 0x0000ffffffe00000ull) + (a & 0x1ff000));
            if (!va)
                goto bad;
            return (u8 *)va + (a & 0xfff);
        }
    }
    {
        void *va = lx_bus_to_va(e & 0x0000fffffffff000ull);
        if (va)
            return (u8 *)va + (a & 0xfff);
    }
bad:
    g_faults++;
    note("[i915m] engine: ppgtt address 0x%lx is not mapped (entry 0x%lx)\n", (unsigned long)a, (unsigned long)e);
    return NULL;
}

// interrupts: one identity a source, two banks (gen11_gt_irq)
static u32 g_ident[2][32];
static u32 g_dw[2], g_sel[2], g_msel;
static volatile int g_ilock;

static void ilock(void)   { while (__atomic_test_and_set(&g_ilock, __ATOMIC_ACQUIRE)) lx_os_sleep_ns(1000); }
static void iunlock(void) { __atomic_clear(&g_ilock, __ATOMIC_RELEASE); }

static void irq_try(void)
{
    unsigned int irq = lx_pci_own_irq();
    if (irq && (g_dw[0] | g_dw[1]) && (i915m_peek(0x190008) >> 31))
        lx_irq_inject(irq);
}

static void gt_irq(int bank, int bit, u32 cls, u32 inst, u32 intr)
{
    ilock();
    g_ident[bank][bit] |= (1u << 31) | (inst << 20) | (cls << 16) | intr;
    g_dw[bank] |= 1u << bit;
    g_irqs++;
    iunlock();
    irq_try();
}

struct eng { const char *name; u32 cls, inst, base; int bank, bit, gt; };
static const struct eng engs[] = {
    { "rcs0",  0, 0, 0x002000, 0, 0,  0 },
    { "bcs0",  3, 0, 0x022000, 0, 15, 0 },
    { "ccs0",  5, 0, 0x01a000, 0, 4,  0 },
    { "vcs0",  1, 0, 0x1c0000, 1, 0,  1 },
    { "vcs2",  1, 2, 0x1d0000, 1, 2,  1 },
    { "vecs0", 2, 0, 0x1c8000, 1, 31, 1 },
    { "gsc0",  4, 6, 0x11a000, 1, 16, 1 },
};

static const struct eng *eng_of(int gt, u32 gclass, u32 mask)
{
    // guc classes: render 0, video 1, enhance 2, blitter 3, compute 4,
    // other/gsc 5; hardware engine classes swap compute (5) and other (4).
    static const u8 guc2hw[] = { 0, 1, 2, 3, 5, 4 };
    if (gclass >= sizeof(guc2hw))
        return NULL;
    u32 cls = guc2hw[gclass];
    for (unsigned i = 0; i < sizeof(engs) / sizeof(engs[0]); i++)
        if (engs[i].gt == gt && engs[i].cls == cls && ((mask >> engs[i].inst) & 1))
            return &engs[i];
    for (unsigned i = 0; i < sizeof(engs) / sizeof(engs[0]); i++)
        if (engs[i].gt == gt && engs[i].cls == cls)
            return &engs[i];
    return NULL;
}

struct ctx {
    u8 reg, sched, queued, media;
    u32 lrca;                  // ggtt address of the image
    const struct eng *e;
    int depth;                 // 0 ring, 1 batch, 2 second level
    u64 pc[3];
    u8 ppgtt[3];
};

static u64 stamp(void) { return (u64)(lx_uptime_ns() * 192ull / 10000ull); }   // 19.2 mhz

static u32 reg_rd(const struct ctx *c, u32 off, int rel)
{
    if (rel)
        off = (off & 0xfff) + c->e->base;
    if (c->media && off < 0x40000)
        off += MEDIA;
    if ((off & 0xfff) == 0x358)
        return (u32)stamp();
    return off < 0x400000 ? i915m_peek(off & ~3u) : 0;
}

static void reg_wr(const struct ctx *c, u32 off, u32 v, int rel)
{
    if (rel)
        off = (off & 0xfff) + c->e->base;
    if (c->media && off < 0x40000)
        off += MEDIA;
    off &= ~3u;
    if (off >= 0x400000 || (off >= 0x190000 && off < 0x191000))
        return;
    // the aux invalidation registers clear their bit 0 (AUX_INV) by themselves
    // once the invalidation is done; the driver polls for the zero.
    u32 aux = off & 0x3ffff;
    if (aux == 0x4208 || aux == 0x4218 || aux == 0x4238 ||
        aux == 0x4248 || aux == 0x4298 || aux == 0x42c8)
        v &= ~1u;
    i915m_poke(off, v);
}

static u32 cmd_len(u32 h)
{
    u32 type = h >> 29, sub = (h >> 27) & 3, op = (h >> 24) & 7;
    if (type == 0) {
        u32 miop = (h >> 23) & 0x3f;
        if (miop < 0x10)
            return 1;
        // MI_FLUSH_DW keeps flags (invalidate BSD) above its 6-bit length;
        // MI_UPDATE_GTT carries a 10-bit PTE count; generic MI is 8 bits.
        // MI_ATOMIC with inline data has a different bias
        if (miop == 0x26)
            return (h & 0x3f) + 2;
        if (miop == 0x20 || miop == 0x23)
            return (h & 0x3ff) + 2;
        if (miop == 0x2f && (h & (1u << 18)))
            return (h & 0xff) + 3;
        return (h & 0xff) + 2;
    }
    if (type == 2)
        return (h & 0xff) + 2;
    if (type != 3)
        return 0;
    if ((h >> 16) == 0x780b)
        return 1;
    if (sub == 0) return op < 2 ? (h & 0xff) + 2 : 0;
    if (sub == 1) return op < 2 ? 1 : 0;
    if (sub == 2) return op < 6 ? (h & 0xffff) + 2 : 0;
    return op < 4 ? (h & 0xff) + 2 : 0;
}

// enough of the blitter for fills and linear copies. tiled surfaces are left
// alone and counted.
static void blit(u64 pml4, const u32 *d, u32 len)
{
    if (i915_model_health_fail())
        return;
    u32 op = (d[0] >> 22) & 0x7f;
    static const u32 bpps[8] = { 1, 2, 4, 8, 16, 12, 0, 0 };
    if (op == 0x44 && len >= 15) {                         // XY_FAST_COLOR_BLT
        u32 bpp = bpps[(d[0] >> 19) & 7], pitch = (d[1] & 0x3ffff) + 1;
        u32 x0 = d[2] & 0xffff, y0 = d[2] >> 16, x1 = d[3] & 0xffff, y1 = d[3] >> 16;
        u64 dst = ((u64)(d[5] & 0xffff) << 32) | d[4];
        if ((d[1] >> 30) || !bpp) { g_unknown++; return; }
        for (u32 y = y0; y < y1; y++)
            for (u32 x = x0; x < x1; ) {
                u64 a = dst + (u64)y * pitch + (u64)x * bpp;
                u32 n = (4096 - (u32)(a & 4095)) / bpp;
                u8 *p = pp(pml4, a);
                if (!p || !n) return;
                if (n > x1 - x) n = x1 - x;
                for (u32 k = 0; k < n; k++)
                    memcpy(p + k * bpp, &d[7], bpp);
                x += n;
            }
        return;
    }
    if (op == 0x42 && len >= 10) {                         // GEN9_XY_FAST_COPY_BLT
        if ((d[0] & ((3u << 20) | (3u << 13))) || (d[1] & (3u << 30)) ||
            ((d[1] >> 24) & 3) != 3) {
            g_unknown++;
            return;
        }
        u32 dp = d[1] & 0x3ffff, y0 = d[2] >> 16, x0 = d[2] & 0xffff, x1 = d[3] & 0xffff, y1 = d[3] >> 16;
        u32 sp = d[7] & 0x3ffff, sx = d[6] & 0xffff, sy = d[6] >> 16;
        u64 dst = ((u64)d[5] << 32) | d[4], src = ((u64)d[9] << 32) | d[8];
        for (u32 y = y0; y < y1; y++)
            for (u32 x = x0; x < x1; x++) {
                u32 *t = pp(pml4, dst + (u64)y * dp + (u64)x * 4);
                u32 *s = pp(pml4, src + (u64)(sy + y - y0) * sp + (u64)(sx + x - x0) * 4);
                if (!t || !s) return;
                *t = *s;
            }
        return;
    }
    g_unknown++;
}

static int sem_ok(u32 op, u32 mem, u32 v)
{
    switch (op) {
    case 0: return mem > v;
    case 1: return mem >= v;
    case 2: return mem < v;
    case 3: return mem <= v;
    case 4: return mem == v;
    default: return mem != v;
    }
}

static int g_engine_stuck;      // an engine fault stood still until the next reset
static int dead_model(void) { return g_engine_stuck || i915m_peek(0x190ff0) == 0xdead; }   // rig: engines stand still

// run one context until its ring is empty. 0 = done, 1 = waiting on a
// semaphore (tried again later), -1 = fault.
static int run_ctx(struct ctx *c, u32 id)
{
    u32 *img = gg((u64)c->lrca + 4096);
    u32 start, size, tail;
    u64 pml4;
    int budget = 4000000;
    if (!img)
        return -1;
    start = img[9] & ~0xfffu;
    size = (img[11] & 0x1ff000) + 4096;
    pml4 = ((u64)img[0x31] << 32) | img[0x33];
    if (c->depth == 0)
        c->pc[0] = img[5] & 0x1ffffc;
    for (;;) {
        u32 h, len, d[1100];
        const u32 *p;
        if (c->depth == 0) {
            tail = READ_ONCE(img[7]) & 0x1ffff8;
            if (c->pc[0] == tail) {
                img[5] = (u32)c->pc[0];
                i915m_poke(c->e->base + 0x34 + (c->media ? 0 : 0), (u32)c->pc[0]);   // RING_HEAD
                i915m_poke(c->e->base + 0x30, tail);
                return 0;
            }
        }
        if (dead_model())
            return 1;
        if (--budget < 0) {
            note("[i915m] engine: context %lu runs without an end at 0x%lx\n", id, (unsigned long)c->pc[c->depth]);
            return -1;
        }
        p = c->depth == 0 ? gg((u64)start + c->pc[0]) :
            c->ppgtt[c->depth] ? pp(pml4, c->pc[c->depth]) : gg(c->pc[c->depth]);
        if (!p)
            return -1;
        h = READ_ONCE(*p);
        len = cmd_len(h);
        g_cmds++;
        if (!len) {
            note("[i915m] engine: unknown command 0x%lx at 0x%lx\n", h, (unsigned long)c->pc[c->depth]);
            {   // where from, and the words before it
                char b[160];
                int n = snprintf(b, sizeof(b), "[i915m]  ctx %u depth %d ppgtt %d ring 0x%lx before:", (unsigned)id, c->depth,
                                 c->ppgtt[c->depth], (unsigned long)c->pc[0]);
                for (int k = 8; k > 0 && c->depth && c->pc[c->depth] >= 32; k--) {
                    const u32 *q = c->ppgtt[c->depth] ? pp(pml4, c->pc[c->depth] - k * 4) : gg(c->pc[c->depth] - k * 4);
                    n += snprintf(b + n, sizeof(b) - n, " %x", q ? *q : 0xdeadu);
                }
                snprintf(b + n, sizeof(b) - n, "\n");
                lx_log(b);
                for (u32 at = 0; !c->depth && at <= c->pc[0] && at < 0x400; at += 32) {
                    n = snprintf(b, sizeof(b), "[i915m]  ring %03x:", at);
                    for (int k = 0; k < 8; k++) {
                        const u32 *q = gg((u64)start + at + k * 4);
                        n += snprintf(b + n, sizeof(b) - n, " %08x", q ? *q : 0xdeadu);
                    }
                    snprintf(b + n, sizeof(b) - n, "\n");
                    lx_log(b);
                }
            }
            g_engine_stuck = 1;     // the engine stands still until a reset, as hardware would
            return -1;
        }
        for (u32 i = 0; i < len && i < 1100; i++) {
            u64 a = c->pc[c->depth] + i * 4;
            const u32 *q;
            if (c->depth == 0)
                a = a % size;
            q = c->depth == 0 ? gg((u64)start + a) : c->ppgtt[c->depth] ? pp(pml4, a) : gg(a);
            if (!q)
                return -1;
            d[i] = READ_ONCE(*q);
        }
#define MEM(g, a) ((g) ? gg(a) : pp(pml4, a))
#define ADDR(i) (((u64)d[(i) + 1] << 32) | (d[i] & ~3u))
        u64 next = c->pc[c->depth] + (u64)len * 4;
        if (c->depth == 0)
            next %= size;
        u32 type = h >> 29, op = (h >> 23) & 0x3f;
        if (type == 0) {
            switch (op) {
            case 0x02:                                    // MI_USER_INTERRUPT
                gt_irq(c->e->bank, c->e->bit, c->e->cls, c->e->inst, 1);
                break;
            case 0x0a:                                    // MI_BATCH_BUFFER_END
                if (c->depth) {
                    c->depth--;
                    continue;
                }
                break;
            case 0x31: {                                  // MI_BATCH_BUFFER_START
                u64 to = ADDR(1) & 0xffffffffffffull;
                int lvl = c->depth;
                c->pc[lvl] = next;
                if ((h & (1u << 22)) || lvl == 0) {        // second level, or from the ring: comes back
                    if (lvl == 2)
                        return -1;
                    c->depth = lvl + 1;
                }
                c->pc[c->depth] = to;
                c->ppgtt[c->depth] = (h >> 8) & 1;
                g_batches++;
                continue;
            }
            case 0x1c: {                                  // MI_SEMAPHORE_WAIT
                u32 cmp = (h >> 12) & 7;
                if (h & (1u << 16)) {                     // MI_SEMAPHORE_REGISTER_POLL
                    u32 roff = d[2] & 0x7ffffc;
                    if (!sem_ok(cmp, reg_rd(c, roff, 0), d[1]))
                        return 1;
                    break;
                }
                u32 *m = MEM(h & (1u << 22), ADDR(2));
                if (!m)
                    return -1;
                if (!sem_ok(cmp, READ_ONCE(*m), d[1])) {
                    // Wa_14014475959/16019325821/14019159160: the request sets
                    // the hold-switchout semaphore in its PPHWSP and waits for
                    // the switchout to clear it. the model runs a context to
                    // its tail, so the switchout is done here.
                    if ((h & (1u << 15)) && (h & (1u << 22)) && cmp == 4 &&
                        d[1] == 0 && READ_ONCE(*m) == 1 &&
                        ADDR(2) == (u64)c->lrca + 0x540) {
                        WRITE_ONCE(*m, 0);
                        break;
                    }
                    if (c->depth == 0)
                        img[5] = (u32)c->pc[0];
                    return 1;
                }
                break;
            }
            case 0x20: {                                  // MI_STORE_DATA_IMM
                u32 n = len - 3;
                for (u32 i = 0; i < n; i++) {
                    u32 *m = MEM(h & (1u << 22), ADDR(1) + i * 4);
                    if (!m)
                        return -1;
                    WRITE_ONCE(*m, d[3 + i]);
                }
                break;
            }
            case 0x21: {                                  // MI_STORE_DWORD_INDEX (status page)
                u32 *m = gg((u64)c->lrca + (d[1] & 0xfff));
                if (m)
                    WRITE_ONCE(*m, d[2]);
                break;
            }
            case 0x22:                                    // MI_LOAD_REGISTER_IMM
                for (u32 i = 1; i + 1 < len && i + 1 < 1100; i += 2)
                    reg_wr(c, d[i] & 0x7ffffc, d[i + 1], (h >> 19) & 1);
                break;
            case 0x23: {                                  // MI_UPDATE_GTT
                u64 g = (u64)(d[1] >> 12);
                for (u32 i = 2; i + 1 < len && i + 1 < 1100; i += 2, g++) {
                    i915m_poke(GSM_OFF + g * 8, d[i]);
                    i915m_poke(GSM_OFF + g * 8 + 4, d[i + 1]);
                }
                break;
            }
            case 0x24: {                                  // MI_STORE_REGISTER_MEM
                u32 *m = MEM(h & (1u << 22), ADDR(2));
                if (!m)
                    return -1;
                WRITE_ONCE(*m, reg_rd(c, d[1] & 0x7ffffc, (h >> 19) & 1));
                break;
            }
            case 0x26: {                                  // MI_FLUSH_DW
                u32 post = (h >> 14) & 3;
                int glob = (d[1] >> 2) & 1;
                if (post) {
                    u64 a = (h & (1u << 21)) ? c->lrca + (d[1] & 0xff8) : (((u64)d[2] << 32) | (d[1] & ~7u));
                    u32 *m = (h & (1u << 21)) ? gg(a) : MEM(glob, a);
                    u64 v = post == 1 ? (len > 4 ? ((u64)d[4] << 32) | d[3] : d[3]) : stamp();
                    if (!m)
                        return -1;
                    WRITE_ONCE(m[0], (u32)v);
                    if (post != 1 || len > 4)
                        WRITE_ONCE(m[1], (u32)(v >> 32));
                }
                if (h & (1u << 8))
                    gt_irq(c->e->bank, c->e->bit, c->e->cls, c->e->inst, 1);
                break;
            }
            case 0x29: {                                  // MI_LOAD_REGISTER_MEM
                u32 *m = MEM(h & (1u << 22), ADDR(2));
                if (!m)
                    return -1;
                reg_wr(c, d[1] & 0x7ffffc, READ_ONCE(*m), (h >> 19) & 1);
                break;
            }
            case 0x2a:                                    // MI_LOAD_REGISTER_REG
                reg_wr(c, d[2] & 0x7ffffc, reg_rd(c, d[1] & 0x7ffffc, (h >> 18) & 1), (h >> 19) & 1);
                break;
            case 0x2e: {                                  // MI_COPY_MEM_MEM
                u32 *t = MEM(h & (1u << 21), ADDR(1)), *s = MEM(h & (1u << 22), ADDR(3));
                if (!t || !s)
                    return -1;
                WRITE_ONCE(*t, READ_ONCE(*s));
                break;
            }
            case 0x2f: {                                  // MI_ATOMIC
                u32 *m = MEM(h & (1u << 22), ADDR(1));
                u32 aop = (h >> 8) & 0xff, v = len > 3 ? d[3] : 0;
                if (!m)
                    return -1;
                if (aop == 0x04) *m = v;                  // move
                else if (aop == 0x05) (*m)++;
                else if (aop == 0x06) (*m)--;
                else if (aop == 0x07) *m += v;
                else if (aop == 0x08) *m -= v;
                else if (aop == 0x0a) *m &= v;
                else if (aop == 0x0b) *m |= v;
                else g_unknown++;
                break;
            }
            default:
                break;
            }
        } else if (type == 2) {
            blit(pml4, d, len);
        } else if ((h >> 16) == 0x7a00) {                  // PIPE_CONTROL
            u32 post = (d[1] >> 14) & 3;
            if (post) {
                u64 a = ((u64)d[3] << 32) | (d[2] & ~7u);
                u32 *m = MEM((d[1] >> 24) & 1, a);
                u64 v = post == 1 ? ((u64)d[5] << 32) | d[4] : post == 3 ? stamp() : 0;
                if (!m)
                    return -1;
                WRITE_ONCE(m[0], (u32)v);
                WRITE_ONCE(m[1], (u32)(v >> 32));
            }
            if (d[1] & (1u << 8))
                gt_irq(c->e->bank, c->e->bit, c->e->cls, c->e->inst, 1);
        }
        c->pc[c->depth] = next;
    }
}

// one guc a gt
struct guc {
    unsigned long base;        // register offset of its gt
    unsigned long scratch, notify;
    int bit;                   // bank 0 interrupt source
    u32 inst;
    int running, ct_on;
    u64 h_desc, h_buf, g_desc, g_buf;
    u32 h_size, g_size;        // in dwords
    volatile int kick;
    struct ctx **ctx;          // this gt's guc id space
    u32 ctx_hi;
};
static struct guc g_guc[2] = {
    { 0,     0x190240, 0x1901f0, 25, 0 },
    { MEDIA, 0x190310, 0x190304, 24, 16 },
};

static struct ctx *ctx_of(struct guc *g, u32 id)
{
    if (id >= NCTX)
        return NULL;
    if (!g->ctx) {
        g->ctx = lx_os_malloc(sizeof(struct ctx *) * NCTX);
        if (!g->ctx)
            return NULL;
        memset(g->ctx, 0, sizeof(struct ctx *) * NCTX);
    }
    if (!g->ctx[id]) {
        g->ctx[id] = lx_os_malloc(sizeof(struct ctx));
        if (!g->ctx[id])
            return NULL;
        memset(g->ctx[id], 0, sizeof(struct ctx));
    }
    return g->ctx[id];
}

static void g2h(struct guc *g, u16 fence, const u32 *m, u32 n)
{
    u32 *desc = gg(g->g_desc);
    u32 tail, used;
    if (!desc || !g->ct_on)
        return;
    tail = READ_ONCE(desc[1]);
    used = (tail + g->g_size - READ_ONCE(desc[0])) % g->g_size;
    if (used + n + 2 >= g->g_size) {
        note("[i915m] guc: the reply buffer is full (%lu of %lu)\n", used, g->g_size);
        return;
    }
    for (u32 i = 0; i <= n; i++) {
        u32 *q = gg(g->g_buf + (u64)tail * 4);
        if (!q)
            return;
        WRITE_ONCE(*q, i ? m[i - 1] : ((u32)fence << 16) | n);
        tail = (tail + 1) % g->g_size;
    }
    wmb();
    WRITE_ONCE(desc[1], tail);
    gt_irq(0, g->bit, 4, g->inst, 1u << 15);
}

static void g2h_event(struct guc *g, u32 action, u32 a, u32 b, u32 n)
{
    u32 m[3] = { (1u << 31) | (1u << 28) | action, a, b };
    g2h(g, 0, m, 1 + n);
}

static u32 slpc(const u32 *m, u32 n)
{
    u32 ev = n > 1 ? (m[1] >> 8) & 0xff : 0xff;
    if (ev == 0 && n > 2) {                        // reset: global state running
        u32 *sh = gg(m[2]);
        if (sh)
            WRITE_ONCE(sh[1], 3);
    } else if (ev == 5 && n > 2) {                 // query task state
        u32 *sh = gg(m[2]);
        if (sh) {
            WRITE_ONCE(sh[32], 1);                 // task_state_data.status
            WRITE_ONCE(sh[33], 0);                 // task_state_data.freq
        }
    }
    return 0;
}

// one action. returns 0 or a guc error, data0 for the reply.
static int action(struct guc *g, const u32 *m, u32 n, u32 *data0)
{
    u32 act = m[0] & 0xffff, id = n > 1 ? m[1] : 0;
    *data0 = 0;
    switch (act) {
    case 0x4000: i915m_poke(g->base + 0xc1dc, 1); i915m_poke(g->base + 0xd3b0, 1u << 7); return 0;   // huc checked
    case 0x4502:
        if (n < 12 || m[2] >= NCTX) return 1;
        {
            struct ctx *c = ctx_of(g, m[2]);
            if (!c)
                return 1;
            if (m[2] > g->ctx_hi)
                g->ctx_hi = m[2];
            memset(c, 0, sizeof(*c));
            c->lrca = m[10] & ~0xfffu;
            c->e = eng_of(g->base != 0, m[3], m[4]);
            c->media = g->base != 0;
            c->reg = c->e != NULL;
            if (!c->e) note("[i915m] guc: no engine for class %lu mask 0x%lx\n", m[3], m[4]);
        }
        return 0;
    case 0x4503: {
        struct ctx *c = g->ctx && id < NCTX ? g->ctx[id] : NULL;
        if (c) c->reg = 0;
        g2h_event(g, 0x4600, id, 0, 1);
        return 0;
    }
    case 0x1000: {
        struct ctx *c = g->ctx && id < NCTX ? g->ctx[id] : NULL;
        if (!c || !c->reg) return 1;
        c->queued = 1;
        return 0;
    }
    case 0x1001: {
        struct ctx *c = g->ctx && id < NCTX ? g->ctx[id] : NULL;
        if (!c || !c->reg) return 1;
        c->sched = n > 2 && m[2];
        if (c->sched) c->queued = 1;
        g2h_event(g, 0x1002, id, n > 2 ? m[2] : 0, 2);
        return 0;
    }
    case 0x7000:
        g2h_event(g, 0x7001, id, 0, 1);
        return 0;
    case 0x3003: *data0 = slpc(m, n); return 0;
    case 0x4100: {                                 // hwconfig: a 16 byte blob
        if (n > 3 && m[3]) {
            u32 *t = gg(((u64)m[2] << 32) | m[1]);
            if (!t)
                return 1;
            for (u32 i = 0; i < 4; i++)
                WRITE_ONCE(t[i], 0);
            *data0 = 0;
        } else {
            *data0 = 16;
        }
        return 0;
    }
    case 0x4601: return 2;                         // parallel submission: not modelled
    case 0x1006: case 0x1007: case 0x1005: case 0x100b: case 0x506: case 0x509: case 0x40: case 0x30:
    case 0x3004: case 0x550a: case 0x5507: case 0x501: case 0x502: case 0x302:
        return 0;
    default:
        note("[i915m] guc: action 0x%lx is not modelled (%lu words)\n", act, n);
        return 2;
    }
}

static void ct_run(struct guc *g)
{
    for (int loops = 0; loops < 4096; loops++) {
        u32 *desc = gg(g->h_desc);
        u32 head, tail, hdr, n, m[64], data0;
        const u32 *q;
        int rc;
        if (!desc)
            return;
        head = READ_ONCE(desc[0]);
        tail = READ_ONCE(desc[1]);
        rmb();
        if (head == tail)
            return;
        q = gg(g->h_buf + (u64)head * 4);
        if (!q)
            return;
        hdr = *q;
        n = hdr & 0xff;
        for (u32 i = 0; i < n && i < 64; i++) {
            q = gg(g->h_buf + (u64)((head + 1 + i) % g->h_size) * 4);
            m[i] = q ? *q : 0;
        }
        WRITE_ONCE(desc[0], (head + 1 + n) % g->h_size);
        if (!n)
            continue;
        rc = action(g, m, n > 64 ? 64 : n, &data0);
        if (((m[0] >> 28) & 7) == 0) {             // a request wants an answer
            u32 r = (1u << 31) | (rc ? (6u << 28) | (u32)rc : (7u << 28) | data0);
            g2h(g, (u16)(hdr >> 16), &r, 1);
        } else if (rc) {
            note("[i915m] guc: action 0x%lx refused (%lu)\n", m[0] & 0xffff, rc);
        }
    }
}

static void mmio_msg(struct guc *g)
{
    u32 m[4], data0 = 0;
    int rc = 0;
    for (int i = 0; i < 4; i++)
        m[i] = i915m_peek(g->scratch + i * 4);
    if (m[0] >> 31)
        return;                                    // our own answer: a ct kick
    switch (m[0] & 0xffff) {
    case 0x0508: {
        u64 v = ((u64)m[3] << 32) | m[2];
        data0 = 1;
        switch (m[1] >> 16) {
        case 0x0902: g->h_buf = v; break;
        case 0x0903: g->h_desc = v; break;
        case 0x0904: g->h_size = m[2] / 4; break;
        case 0x0905: g->g_buf = v; break;
        case 0x0906: g->g_desc = v; break;
        case 0x0907: g->g_size = m[2] / 4; break;
        default: break;                            // others are accepted, nothing here reads them
        }
        break;
    }
    case 0x4509:
        g->ct_on = m[1] & 1;
        break;
    default:
        rc = action(g, m, 4, &data0);
        break;
    }
    i915m_poke(g->scratch, (1u << 31) | (rc ? (6u << 28) | (u32)rc : (7u << 28) | data0));
}

static int guc_thread(void *arg)
{
    (void)arg;
    for (;;) {
        // read before looking for work: a doorbell in between must end the sleep
        unsigned int w = __atomic_load_n(&g_wake, __ATOMIC_ACQUIRE);
        int busy = 0, waiting = 0;
        for (int i = 0; i < 2; i++) {
            struct guc *g = &g_guc[i];
            if (!g->running)
                continue;
            if (__atomic_exchange_n(&g->kick, 0, __ATOMIC_ACQ_REL)) {
                mmio_msg(g);
                busy = 1;
            }
            if (g->ct_on)
                ct_run(g);
            for (u32 id = 0; id <= g->ctx_hi && id < NCTX; id++) {
                struct ctx *c = g->ctx ? g->ctx[id] : NULL;
                if (!c || !c->queued || !c->reg || !c->sched)
                    continue;
                c->queued = 0;
                int rc = run_ctx(c, id);
                if (rc > 0) {
                    c->queued = 1;                 // a semaphore: look again
                    waiting = 1;
                } else if (rc < 0) {
                    c->reg = 0;                    // stands still like a hung engine; the driver's own check finds it
                } else {
                    busy = 1;
                }
            }
        }
        irq_try();
        if (busy)
            continue;
        if (waiting) {
            lx_os_sleep_ns(1000ull);
            continue;
        }
        lx_os_futex_wait(&g_wake, w, 200000000ll);
    }
    return 0;
}

static void gt_stop(unsigned long base)
{
    struct guc *g = base ? &g_guc[1] : &g_guc[0];
    // as hardware: the guc is held in reset without its firmware until the
    // driver uploads it again (DMA_CTRL), and its contexts are gone.
    g->running = 0;
    g->ct_on = 0;
    g_engine_stuck = 0;
    if (g->ctx) {
        for (u32 i = 0; i <= g->ctx_hi && i < NCTX; i++)
            if (g->ctx[i])
                memset(g->ctx[i], 0, sizeof(*g->ctx[i]));
        g->ctx_hi = 0;
    }
}

int i915m_guc_read(unsigned long off, u32 *v)
{
    unsigned long o = off >= MEDIA && off < MEDIA + 0x40000 ? off - MEDIA : off;
    struct guc *g = o != off ? &g_guc[1] : &g_guc[0];
    switch (o) {
    case 0xc000:                                   // GUC_STATUS
        *v = g->running ? (0x76u << 1) | (0xF0u << 8) | (2u << 30) : 1;
        return 1;
    case 0x913c: *v = o == off ? 0xf : 0; return 1;        // geometry dss: 4 xe cores
    case 0x9144: *v = o == off ? 0xf : 0; return 1;        // compute dss
    case 0x9134: *v = 0xff; return 1;                      // eus of a dss
    case 0x9140: *v = o != off ? 0x5 | (1u << 16) : 0; return 1;   // vcs0, vcs2, vecs0
    case 0x941c: *v = 0; return 1;                          // reset done
    case 0xc314: *v = i915m_peek(off) & ~1u; return 1;      // firmware dma done
    case 0xcee8: *v = 0; return 1;                          // guc tlb invalidation done
    default: break;
    }
    if ((off & 0xfff) == 0x358 && off < 0x400000) { *v = (u32)stamp(); return 1; }
    switch (off) {
    case 0x190010: {
        u32 d = 0;
        for (int p = 0; p < 4; p++) d |= i915m_peek(0x44408 + 0x10 * p);
        *v = (g_dw[0] ? 1u : 0) | (g_dw[1] ? 2u : 0) | (d ? 1u << 16 : 0);
        g_msel = *v;
        return 1;
    }
    case 0x190008: {
        u32 d = 0;
        for (int p = 0; p < 4; p++) d |= i915m_peek(0x44408 + 0x10 * p);
        *v = (i915m_peek(off) & (1u << 31)) | ((d | g_dw[0] | g_dw[1]) ? 1u : 0);
        return 1;
    }
    case 0x190018: *v = g_dw[0]; return 1;
    case 0x19001c: *v = g_dw[1]; return 1;
    case 0x190060: case 0x190064: {
        int b = (off >> 2) & 1, bit = g_sel[b] ? __builtin_ctz(g_sel[b]) : 0;
        *v = g_ident[b][bit];
        return 1;
    }
    default: return 0;
    }
}

int i915m_guc_write(unsigned long off, u32 *v)
{
    unsigned long base = off >= MEDIA && off < MEDIA + 0x40000 ? MEDIA : 0, o = off - base;
    for (int i = 0; i < 2; i++)
        if (off == g_guc[i].notify) {
            __atomic_store_n(&g_guc[i].kick, 1, __ATOMIC_RELEASE);
            __atomic_fetch_add(&g_wake, 1, __ATOMIC_RELEASE);
            lx_os_futex_wake(&g_wake, 0x7fffffff);
            return 1;
        }
    switch (off) {
    case 0x190018: ilock(); g_dw[0] &= ~*v; iunlock(); *v = 0; return 1;
    case 0x19001c: ilock(); g_dw[1] &= ~*v; iunlock(); *v = 0; return 1;
    case 0x190070: g_sel[0] = *v; return 1;
    case 0x190074: g_sel[1] = *v; return 1;
    case 0x190060: case 0x190064: {
        int b = (off >> 2) & 1, bit = g_sel[b] ? __builtin_ctz(g_sel[b]) : 0;
        if (*v >> 31) g_ident[b][bit] = 0;
        return 1;
    }
    default: break;
    }
    if (o == 0x941c && *v) {                       // GDRST: full or guc
        if (*v & ((1u << 0) | (1u << 3)))
            gt_stop(base);
        i915m_poke(0x190ff0, 0);        // a reset releases the test hang
        g_engine_stuck = 0;
        *v = 0;
        return 1;
    }
    if (o == 0xc314 && (*v & (1u << 16)) && (*v & 1)) {     // DMA_CTRL start
        if (!((*v >> 1) & 1)) {}                   // the huc's copy sets bit 1, both are done at once
        if (*v & (1u << 4)) {                      // UOS_MOVE: the guc's own code
            g_guc[base ? 1 : 0].running = 1;
            if (!g_thread) {
                g_thread = 1;
                lx_task_spawn("i915-model-guc", guc_thread, NULL);
                lx_log("[i915m] guc and engines on\n");
            }
        }
        *v = 0;
        return 1;
    }
    return 0;
}

void i915m_guc_summary(void)
{
    char line[160];
    if (!g_thread)
        return;
    snprintf(line, sizeof(line), "[i915m] engines: %lu commands, %lu batches, %lu interrupts, %lu bad addresses, %lu blits left out\n",
             g_cmds, g_batches, g_irqs, g_faults, g_unknown);
    lx_log(line);
}

// end of file.
