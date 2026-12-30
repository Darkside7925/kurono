#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/timer.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "hw/pci/pcie.h"
#include "hw/qdev-properties.h"
#include "gb205_abi.h"

#define TYPE_GB205 "gb205"
OBJECT_DECLARE_SIMPLE_TYPE(Gb205, GB205)

#define BAR0_SIZE   (64 * MiB)
#define BAR1_SIZE   (256 * MiB)
#define BAR2_SIZE   (32 * MiB)
#define EMEM_SIZE   8192
#define MSG_MAX     (64 * KiB)
#define PGMASK      0x000ffffffffff000ull

#define GSP         0x110000u
#define VFN         0xb80000u
#define DOORBELL    (VFN + 0x30000 + 0x90)
#define VEC_GSP     129
#define VEC_NONSTALL 32          /* + engine index */
#define NCE         3
#define H_CLIENT    0xc1d0ffffu
#define H_DEVICE    0xabcd0080u
#define H_SUBDEV    0xabcd2080u

typedef struct Obj {
    uint32_t client, parent, handle, cls;
    uint64_t pd;                 /* address spaces: top page directory */
} Obj;

typedef struct Chan {
    bool used, on, dead, waiting;
    uint32_t client, handle, vas, engine;
    uint64_t gpfifo, userd;
    uint32_t entries, get;
    uint64_t pb_va;              /* rest of the entry being run */
    uint32_t pb_words;
    uint32_t left, mthd, subc, mode;
    uint32_t host[64];
    uint32_t cls[8];
    uint32_t ce[0x800 / 4];
} Chan;

enum { AP_VID = 0, AP_PEER = 1, AP_COH = 2, AP_NCOH = 3 };

struct Gb205 {
    PCIDevice pdev;
    MemoryRegion bar0, bar1, bar2;
    uint32_t *reg;               /* bar0 as plain storage, touched lazily */
    uint8_t *known;              /* one bit per register: seen in the log */
    uint8_t *vram;
    uint64_t vram_size;
    uint32_t vram_mb, after, lit;
    char *fault, *logname;
    FILE *log;

    uint8_t emem[EMEM_SIZE];
    uint32_t emem_ptr;

    QEMUTimer *boot, *rpc, *run, *rc;
    int rc_chid;
    uint64_t rc_va;
    int stage;                   /* 0 off, 1 fsp told, 2 fmc up, 3 rm up, 4 unloaded, 5 dead */
    uint64_t fmc_args, wpr, libos, rmargs, shm, cmdq, statq;
    uint32_t n_tiled;
    uint32_t cmdq_n, cmdq_rptr, statq_wptr, stat_seq, seq_in;
    uint8_t *msg;
    uint32_t msg_len, msg_total;
    uint32_t n_msg, n_ctrl, n_reply, n_copy, n_sem, n_3d, n_dma_fail;
    uint64_t copied;

    uint32_t leaf[8], leaf_en[8];
    bool armed, level;
    uint64_t bar1_pd, bar2_entry;
    GArray *objs;
    uint32_t gen_handle;
    Chan ch[256];
};

static void G_GNUC_PRINTF(2, 3) say(Gb205 *s, const char *fmt, ...)
{
    va_list ap;
    if (!s->log) {
        return;
    }
    fprintf(s->log, "[gb205] %8.3f ", qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) / 1000.0);
    va_start(ap, fmt);
    vfprintf(s->log, fmt, ap);
    va_end(ap);
    fputc('\n', s->log);
    fflush(s->log);
}

static bool faulty(Gb205 *s, const char *name)
{
    return s->fault && !strcmp(s->fault, name);
}

static uint32_t g32(const uint8_t *p, uint64_t o) { return ldl_le_p(p + o); }
static uint64_t g64(const uint8_t *p, uint64_t o) { return ldq_le_p(p + o); }
static void p32(uint8_t *p, uint64_t o, uint32_t v) { stl_le_p(p + o, v); }
static void p64(uint8_t *p, uint64_t o, uint64_t v) { stq_le_p(p + o, v); }

/* interrupts: 8 leaves of 32 vectors, one top word, one msi */
static void irq_update(Gb205 *s)
{
    bool lv = false;
    for (int i = 0; i < 8; i++) {
        lv |= (s->leaf[i] & s->leaf_en[i]) != 0;
    }
    lv &= s->armed;
    if (lv != s->level) {
        s->level = lv;
        if (msi_enabled(&s->pdev)) {
            if (lv) {
                msi_notify(&s->pdev, 0);
            }
        } else {
            pci_set_irq(&s->pdev, lv);
        }
    }
}

static void irq_raise(Gb205 *s, int vec)
{
    s->leaf[vec / 32] |= 1u << (vec % 32);
    irq_update(s);
}

/* the card's own view of memory */
static bool dma(Gb205 *s, uint64_t a, void *b, uint64_t n, bool wr)
{
    MemTxResult r = wr ? pci_dma_write(&s->pdev, a, b, n) : pci_dma_read(&s->pdev, a, b, n);
    if (r != MEMTX_OK) {
        s->n_dma_fail++;
        say(s, "system memory %s at 0x%" PRIx64 " len %" PRIu64 " was refused",
            wr ? "write" : "read", a, n);
        return false;
    }
    return true;
}

static bool phys(Gb205 *s, int ap, uint64_t a, void *b, uint64_t n, bool wr)
{
    if (ap == AP_COH || ap == AP_NCOH) {
        return dma(s, a, b, n, wr);
    }
    if (ap != AP_VID || a >= s->vram_size || n > s->vram_size - a) {
        return false;
    }
    if (wr) {
        memcpy(s->vram + a, b, n);
    } else {
        memcpy(b, s->vram + a, n);
    }
    return true;
}

/* version 3 page tables: 56 47 38 29 21, then 64k or 4k tables */
static bool walk(Gb205 *s, uint64_t pd, uint64_t entry0, uint64_t va,
                 int *ap, uint64_t *pa, uint64_t *left, bool *ro)
{
    static const int shift[] = { 56, 47, 38, 29 };
    static const int bits[] = { 1, 9, 9, 9 };
    int t = AP_VID;
    uint64_t e = 0, d[2];

    for (int l = 0; l < 4; l++) {
        uint64_t idx = (va >> shift[l]) & ((1u << bits[l]) - 1);
        if (l == 0 && entry0) {
            if (idx) {
                return false;
            }
            e = entry0;
        } else if (!phys(s, t, pd + idx * 8, &e, 8, false)) {
            return false;
        }
        e = le64_to_cpu(e);
        if (e & 1) {             /* a big leaf this high is not used */
            return false;
        }
        int a = (e >> 1) & 3;
        if (!a) {
            return false;
        }
        t = a == 1 ? AP_VID : a;
        pd = e & PGMASK;
    }
    if (!phys(s, t, pd + ((va >> 21) & 0xff) * 16, d, 16, false)) {
        return false;
    }
    d[0] = le64_to_cpu(d[0]);
    d[1] = le64_to_cpu(d[1]);
    int sh = 21;
    if (d[0] & 1) {
        e = d[0];
    } else {
        e = 0;
        int a = (d[0] >> 1) & 3;
        if (a) {
            uint64_t tb = d[0] & 0x000fffffffffff00ull;
            if (!phys(s, a == 1 ? AP_VID : a, tb + ((va >> 16) & 0x1f) * 8, &e, 8, false)) {
                return false;
            }
            e = le64_to_cpu(e);
            sh = 16;
        }
        a = (d[1] >> 1) & 3;
        if (!(e & 1) && a) {
            if (!phys(s, a == 1 ? AP_VID : a, (d[1] & PGMASK) + ((va >> 12) & 0x1ff) * 8, &e, 8, false)) {
                return false;
            }
            e = le64_to_cpu(e);
            sh = 12;
        }
    }
    if (!(e & 1)) {
        return false;
    }
    uint64_t off = va & ((1ull << sh) - 1);
    *ap = (e >> 1) & 3;
    *pa = (e & PGMASK) + off;
    *left = (1ull << sh) - off;
    /* pcf: bit 2 is read only in the encodings the driver uses */
    if (ro) {
        *ro = ((e >> 3) & 0x1f) & 0x04;
    }
    return true;
}

static bool va_rw(Gb205 *s, uint64_t pd, uint64_t e0, uint64_t va, void *buf, uint64_t n, bool wr,
                  uint64_t *bad)
{
    uint8_t *b = buf;
    while (n) {
        int ap;
        uint64_t pa, left;
        if (!walk(s, pd, e0, va, &ap, &pa, &left, NULL)) {
            if (bad) {
                *bad = va;
            }
            return false;
        }
        uint64_t k = MIN(n, left);
        if (!phys(s, ap, pa, b, k, wr)) {
            if (bad) {
                *bad = va;
            }
            return false;
        }
        b += k;
        va += k;
        n -= k;
    }
    return true;
}

/* objects the resource manager knows */
static Obj *obj_find(Gb205 *s, uint32_t client, uint32_t handle)
{
    for (guint i = 0; i < s->objs->len; i++) {
        Obj *o = &g_array_index(s->objs, Obj, i);
        if (o->client == client && o->handle == handle) {
            return o;
        }
    }
    return NULL;
}

static void obj_add(Gb205 *s, uint32_t client, uint32_t parent, uint32_t handle, uint32_t cls)
{
    Obj o = { client, parent, handle, cls, 0 };
    g_array_append_val(s->objs, o);
}

/* the object goes first, then its children, so an odd handle cannot loop */
static void obj_free(Gb205 *s, uint32_t client, uint32_t handle)
{
    Obj *o = obj_find(s, client, handle);

    if (!o) {
        return;
    }
    g_array_remove_index_fast(s->objs, o - &g_array_index(s->objs, Obj, 0));
    for (int i = 0; i < ARRAY_SIZE(s->ch); i++) {
        if (s->ch[i].used && s->ch[i].client == client && s->ch[i].handle == handle) {
            memset(&s->ch[i], 0, sizeof(s->ch[i]));
        }
    }
    for (guint i = 0; i < s->objs->len;) {
        Obj c = g_array_index(s->objs, Obj, i);
        if (c.client == client && c.parent == handle && c.cls != A_CLS_ROOT) {
            obj_free(s, client, c.handle);
            i = 0;
        } else {
            i++;
        }
    }
}

/* message to the driver: 48 byte element head, 32 byte rpc head, payload */
static void stat_push(Gb205 *s, uint32_t fn, uint32_t result, const uint8_t *pay, uint32_t n)
{
    const uint32_t room = MSG_MAX - 48 - 32;
    bool first = true;

    do {
        uint32_t k = MIN(n, room);
        uint32_t pages = DIV_ROUND_UP(48 + 32 + k, 4096);
        g_autofree uint8_t *m = g_malloc0(pages * 4096);
        uint64_t sum = 0;
        p32(m, 36, s->stat_seq++);
        p32(m, 40, pages);
        p32(m, 48, 0x03000000);
        p32(m, 52, 0x43505256);
        p32(m, 56, 32 + k);
        p32(m, 60, first ? fn : A_FN_CONTINUATION);
        p32(m, 64, result);
        p32(m, 68, result);
        memcpy(m + 80, pay, k);
        for (uint32_t i = 0; i < pages * 4096; i += 8) {
            sum ^= g64(m, i);
        }
        p32(m, 32, (uint32_t)(sum >> 32) ^ (uint32_t)sum);
        s->n_reply++;
        if (faulty(s, "bad-sum") && s->n_reply == s->after) {
            say(s, "fault: answer %u is damaged", s->n_reply);
            p32(m, 60, 0xdead);
        }
        for (uint32_t p = 0; p < pages; p++) {
            if (!dma(s, s->statq + 4096 + (uint64_t)s->statq_wptr * 4096, m + p * 4096, 4096, true)) {
                return;
            }
            s->statq_wptr = (s->statq_wptr + 1) % s->cmdq_n;
        }
        uint32_t w = cpu_to_le32(s->statq_wptr);
        dma(s, s->statq + A_TX_O_WPTR, &w, 4, true);
        pay += k;
        n -= k;
        first = false;
    } while (n);
    s->reg[(GSP + 0x8) / 4] |= 0x40;
    irq_raise(s, VEC_GSP);
}

static void post_rc(Gb205 *s, int chid, uint64_t va, const char *why)
{
    uint8_t ev[A_RC_SIZE] = { 0 };
    say(s, "channel %d stopped: %s (0x%" PRIx64 ")", chid, why, va);
    s->ch[chid].dead = true;
    p32(ev, A_RC_ENGINE, s->ch[chid].engine);
    p32(ev, A_RC_CHID, chid);
    p32(ev, A_RC_TYPE, 31);      /* mmu fault */
    p32(ev, A_RC_FAULT_LO, va);
    p32(ev, A_RC_FAULT_HI, va >> 32);
    stat_push(s, A_FN_EVENT_RC, 0, ev, sizeof(ev));
}

/* the driver registers NV_VGPU_MSG_EVENT_RC_TRIGGERED in r535_gsp_oneinit. Its handler,
    * r535_fifo_rc_triggered in r535/fifo.c, logs the event and calls r535_fifo_rc_chid,
    * which runs nvkm_chan_error. That disables the channel and raises the killed event,
    * which nouveau_chan.c turns into nouveau_channel_killed. base.c sets
    * fifo->timeout.chan_msec = 10000, but that is the driver's runlist wait, not the
    * firmware watchdog period, which is not in this source. The real GSP is assumed to
    * post the event about 10 s after a channel stops making progress. */
static void rc_fire(void *opaque)
{
    Gb205 *s = opaque;
    int chid = s->rc_chid;

    s->rc_chid = -1;
    if (chid < 0 || chid >= (int)ARRAY_SIZE(s->ch) || !s->ch[chid].used || s->stage != 3) {
        return;
    }
    post_rc(s, chid, s->rc_va, "channel watchdog");
}

static uint32_t rm_alloc(Gb205 *s, uint8_t *p, uint32_t n)
{
    uint32_t cl = g32(p, A_ALLOC_CLIENT), par = g32(p, A_ALLOC_PARENT);
    uint32_t h = g32(p, A_ALLOC_OBJECT), cls = g32(p, A_ALLOC_CLASS);
    uint32_t psz = g32(p, A_ALLOC_PSIZE);
    uint8_t *a = p + A_ALLOC_PARAMS;
    Obj *po = obj_find(s, cl, par);

    if (A_ALLOC_PARAMS + psz > n) {
        return 0x1f;             /* invalid argument */
    }
    if (cls == A_CLS_ROOT) {
        if (h != cl || obj_find(s, cl, h)) {
            return 0x1f;
        }
        obj_add(s, cl, 0, h, cls);
        return 0;
    }
    if (!po) {
        say(s, "alloc class 0x%x: no parent 0x%x in client 0x%x", cls, par, cl);
        return 0x57;             /* object not found */
    }
    if (h == 0) {
        /* rmapi's clientAssignResourceHandle picks a free handle when hResource is 0
         * (open-gpu-kernel-modules src/nvidia/src/libraries/resserv/src/rs_client.c). */
        do {
            h = 0xE0000000u | (s->gen_handle++ & 0x0fffffffu);
        } while (obj_find(s, cl, h));
        p32(p, A_ALLOC_OBJECT, h);
    }
    if (obj_find(s, cl, h)) {
        say(s, "alloc class 0x%x: handle 0x%x in use in client 0x%x (parent 0x%x)",
            cls, h, cl, par);
        return 0x19;             /* handle in use */
    }
    switch (cls) {
    case A_CLS_DEVICE:
        if (po->cls != A_CLS_ROOT) {
            return 0x36;
        }
        break;
    case A_CLS_SUBDEVICE:
    case A_CLS_VASPACE:
        if (po->cls != A_CLS_DEVICE) {
            return 0x36;
        }
        break;
    case A_CLS_EVENT:
        break;
    case A_CLS_GPFIFO: {
        uint32_t f = g32(a, A_CHAN_FLAGS);
        uint32_t id = ((f >> A_CHAN_F_USERD_PAGE_LO) & A_CHAN_F_USERD_PAGE_MASK) * 8 +
                      ((f >> A_CHAN_F_USERD_IDX_LO) & A_CHAN_F_USERD_IDX_MASK);
        Obj *v = obj_find(s, cl, g32(a, A_CHAN_VAS));
        if (po->cls != A_CLS_DEVICE || !v || v->cls != A_CLS_VASPACE) {
            say(s, "channel %u: bad parent or address space", id);
            return 0x57;
        }
        if (id >= ARRAY_SIZE(s->ch) || s->ch[id].used) {
            say(s, "channel %u: not free", id);
            return 0x1a;
        }
        Chan *c = &s->ch[id];
        memset(c, 0, sizeof(*c));
        c->used = true;
        c->client = cl;
        c->handle = h;
        c->vas = v->handle;
        c->engine = g32(a, A_CHAN_ENGINE);
        c->gpfifo = g64(a, A_CHAN_GPFIFO);
        c->entries = g32(a, A_CHAN_ENTRIES);
        c->userd = g64(a, A_CHAN_USERD);
        say(s, "channel %u: engine %u gpfifo 0x%" PRIx64 " x%u userd 0x%" PRIx64 " space 0x%" PRIx64,
            id, c->engine, c->gpfifo, c->entries, c->userd, v->pd);
        break;
    }
    case A_CLS_COPY: case A_CLS_3D: case A_CLS_COMPUTE: case A_CLS_2D: case A_CLS_I2M: {
        if (po->cls != A_CLS_GPFIFO) {
            return 0x36;
        }
        /* rm allocates the engine object on the channel (r535/ce.c), which binds
         * its class to the fixed subchannel (push906f.h: GR 0, compute 1, 2D 3,
         * M2MF/DmaCopy 4). */
        int subc = cls == A_CLS_COPY || cls == A_CLS_I2M ? 4 :
                   cls == A_CLS_2D ? 3 : cls == A_CLS_3D ? 0 :
                   cls == A_CLS_COMPUTE ? 1 : -1;
        for (int i = 0; i < ARRAY_SIZE(s->ch); i++) {
            if (s->ch[i].used && s->ch[i].client == cl && s->ch[i].handle == par && subc >= 0) {
                s->ch[i].cls[subc] = cls & 0xffff;
            }
        }
        break;
    }
    default:
        say(s, "alloc of class 0x%x is not modelled", cls);
        return 0x22;             /* invalid class */
    }
    obj_add(s, cl, par, h, cls);
    return 0;
}

static void dev_entry(uint8_t *a, int i, uint32_t rmtype, uint32_t desc, int runlist)
{
    uint8_t *e = a + A_DEVINFO_0 + i * A_DEVINFO_STRIDE + A_DEVINFO_DATA;
    p32(e, A_EI_DESC * 4, desc);
    p32(e, A_EI_RMTYPE * 4, rmtype);
    p32(e, A_EI_RUNLIST * 4, runlist);
    p32(e, A_EI_PRIBASE * 4, 0xc00000 + runlist * 0x10000);
}

static void intr_entry(uint8_t *a, int i, uint32_t eng, uint32_t stall, uint32_t non)
{
    uint8_t *e = a + A_INTR_0 + i * A_INTR_STRIDE;
    p32(e, A_INTR_O_ENG, eng);
    p32(e, A_INTR_O_STALL, stall);
    p32(e, A_INTR_O_NONSTALL, non);
}

static uint32_t rm_control(Gb205 *s, uint8_t *p, uint32_t n)
{
    uint32_t cl = g32(p, A_CTRL_CLIENT), h = g32(p, A_CTRL_OBJECT), cmd = g32(p, A_CTRL_CMD);
    uint32_t psz = g32(p, A_CTRL_PSIZE);
    uint8_t *a = p + A_CTRL_PARAMS;
    Obj *o = obj_find(s, cl, h), *v;

    if (A_CTRL_PARAMS + psz > n) {
        return 0x1f;
    }
    if (!o) {
        say(s, "control 0x%x: no object 0x%x in client 0x%x", cmd, h, cl);
        return 0x57;
    }
    s->n_ctrl++;
    if (faulty(s, "rpc-error") && s->n_ctrl == s->after) {
        say(s, "fault: control %u (0x%x) fails", s->n_ctrl, cmd);
        return 0x65;
    }
    switch (cmd) {
    case (uint32_t)A_CMD_GPC_INFO:
        p32(a, A_GPC_INFO_MASK, 0x1f);
        return 0;
    case (uint32_t)A_CMD_TPC_INFO:
        p32(a, A_TPC_INFO_MASK, 0x1f);
        return 0;
    case (uint32_t)A_CMD_INTR_TABLE:
        p32(a, A_INTR_LEN, 3 + NCE);
        intr_entry(a, 2 + NCE, A_MC_CE0, 170, VEC_NONSTALL + 8);
        intr_entry(a, 0, A_MC_GSP, VEC_GSP, ~0u);
        intr_entry(a, 1, A_MC_GR0, 160, VEC_NONSTALL);
        for (int i = 0; i < NCE; i++) {
            intr_entry(a, 2 + i, A_MC_CE0 + 4 + i, 161 + i, VEC_NONSTALL + 1 + i);
        }
        return 0;
    case (uint32_t)A_CMD_DEVINFO:
        /* ce0 shares the graphics runlist, as on the card: programs copy from
         * their graphics channel with it. ce4 and up have their own */
        p32(a, A_DEVINFO_N, 2 + NCE);
        dev_entry(a, 0, A_RM_ENG_GR0, 0x100, 0);
        dev_entry(a, 1, A_RM_ENG_COPY0, 0x200, 0);
        for (int i = 0; i < NCE; i++) {
            dev_entry(a, 2 + i, A_RM_ENG_COPY0 + 4 + i, 0x204 + i, 1 + i);
        }
        return 0;
    case (uint32_t)A_CMD_CE_FAULTBUF:
        p32(a, 0, 0x5000);
        return 0;
    case (uint32_t)A_CMD_FALCON_INFO:
        p32(a, 0, 0);
        return 0;
    case (uint32_t)A_CMD_GR_CTXBUFS:
        for (int i = 0; i < A_GR_CTXBUF_N; i++) {
            p32(a, A_GR_CTXBUF0 + i * A_GR_CTXBUF_STRIDE, 0x20000);
        }
        return 0;
    case (uint32_t)A_CMD_VAS_SET_PD:
        v = obj_find(s, cl, g32(a, A_SET_PD_VAS));
        if (!v || v->cls != A_CLS_VASPACE) {
            return 0x57;
        }
        v->pd = g64(a, A_SET_PD_ADDR);
        return 0;
    case (uint32_t)A_CMD_VAS_UNSET_PD:
        v = obj_find(s, cl, g32(a, A_UNSET_PD_VAS));
        if (!v) {
            return 0x57;
        }
        v->pd = 0;
        return 0;
    case (uint32_t)A_CMD_VAS_COPY_PDES:
        if (o->cls != A_CLS_VASPACE || !g32(a, A_COPY_PDES_N)) {
            return 0x1f;
        }
        o->pd = g64(a, A_COPY_PDES_L0);
        return 0;
    case (uint32_t)A_CMD_CHAN_SCHED:
        for (int i = 0; i < ARRAY_SIZE(s->ch); i++) {
            if (s->ch[i].used && s->ch[i].client == cl && s->ch[i].handle == h) {
                s->ch[i].on = a[A_CHAN_SCHED_ENABLE];
            }
        }
        return 0;
    case (uint32_t)A_CMD_CHAN_BIND:
    case (uint32_t)A_CMD_PROMOTE_CTX:
    case (uint32_t)A_CMD_EVENT_SET:
        return 0;
    default:
        say(s, "control 0x%08x is not modelled", cmd);
        return 0x56;             /* not supported */
    }
}

static void static_info(Gb205 *s, uint8_t *p)
{
    uint64_t rsvd = 64 * MiB, fb = s->vram_size - rsvd;

    p32(p, A_STATIC_HCLIENT, H_CLIENT);
    p32(p, A_STATIC_HDEVICE, H_DEVICE);
    p32(p, A_STATIC_HSUBDEVICE, H_SUBDEV);
    /* rm keeps its own page directory for bar1 at the top of memory */
    s->bar1_pd = s->vram_size - 1 * MiB;
    p64(p, A_STATIC_BAR1PDE, s->bar1_pd);
    p64(p, A_STATIC_BAR2PDE, s->vram_size - 2 * MiB);
    p32(p, A_STATIC_NUMFB, 2);
    p64(p, A_STATIC_FB0 + A_FBREG_BASE, 0);
    p64(p, A_STATIC_FB0 + A_FBREG_LIMIT, fb - 1);
    p[A_STATIC_FB0 + A_FBREG_COMPR] = 1;
    p[A_STATIC_FB0 + A_FBREG_ISO] = 1;
    p64(p, A_STATIC_FB0 + A_FBREG_SIZE + A_FBREG_BASE, fb);
    p64(p, A_STATIC_FB0 + A_FBREG_SIZE + A_FBREG_LIMIT, s->vram_size - 1);
    p64(p, A_STATIC_FB0 + A_FBREG_SIZE + A_FBREG_RESERVED, rsvd);
    p64(p, A_STATIC_WPR_NONWPR, fb);
    p64(p, A_STATIC_WPR_FRTS, s->vram_size - 8 * MiB);
}

static void rpc_handle(Gb205 *s, uint32_t fn, uint8_t *p, uint32_t n)
{
    uint32_t st;

    switch (fn) {
    case A_FN_SET_SYSTEM_INFO:
        if (n < A_SYSINFO_SIZE || g64(p, A_SYSINFO_BAR0) != pci_get_bar_addr(&s->pdev, 0) ||
            g64(p, A_SYSINFO_BAR1) != pci_get_bar_addr(&s->pdev, 1) ||
            g64(p, A_SYSINFO_BAR2) != pci_get_bar_addr(&s->pdev, 3) ||
            g32(p, A_SYSINFO_DEVID) != 0x2f5810de) {
            say(s, "system info does not match this card");
        } else {
            say(s, "system info ok");
        }
        return;                  /* no answer */
    case A_FN_SET_REGISTRY:
        say(s, "registry ok");
        return;
    case A_FN_STATIC_INFO:
        if (n < A_STATIC_SIZE) {
            stat_push(s, fn, 0x1f, p, n);
            return;
        }
        memset(p, 0, n);
        static_info(s, p);
        break;
    case A_FN_ALLOC:
        st = rm_alloc(s, p, n);
        p32(p, A_ALLOC_STATUS, st);
        break;
    case A_FN_CONTROL:
        st = rm_control(s, p, n);
        p32(p, A_CTRL_STATUS, st);
        break;
    case A_FN_FREE:
        obj_free(s, g32(p, A_FREE_ROOT), g32(p, A_FREE_OLD));
        break;
    case A_FN_UPDATE_BAR_PDE:
        if (g32(p, A_BARPDE_TYPE) == A_BARPDE_BAR2) {
            s->bar2_entry = g64(p, A_BARPDE_VALUE);
            say(s, "bar2 page tables %s", s->bar2_entry ? "set" : "cleared");
        }
        break;
    case A_FN_UNLOAD:
        stat_push(s, fn, 0, p, n);
        s->stage = 4;
        s->reg[(GSP + 0x40) / 4] = 0x80000000;
        s->reg[(GSP + 0x1388) / 4] = 0x10;
        say(s, "driver unloaded: messages=%u controls=%u copies=%u bytes=%" PRIu64
            " semaphores=%u 3d_methods=%u refused_dma=%u objects_left=%u",
            s->n_msg, s->n_ctrl, s->n_copy, s->copied, s->n_sem, s->n_3d, s->n_dma_fail,
            s->objs->len);
        return;
    default:
        say(s, "message %u is not modelled", fn);
        stat_push(s, fn, 0x56, p, n);
        return;
    }
    stat_push(s, fn, 0, p, n);
}

static void rpc_run(void *opaque)
{
    Gb205 *s = opaque;
    uint32_t w;

    while (s->stage == 3) {
        uint8_t head[80];
        if (!dma(s, s->cmdq + A_TX_O_WPTR, &w, 4, false)) {
            return;
        }
        w = le32_to_cpu(w);
        if (w >= s->cmdq_n) {
            say(s, "command queue write index %u is out of range", w);
            s->stage = 5;
            return;
        }
        if (w == s->cmdq_rptr) {
            return;
        }
        if (!dma(s, s->cmdq + 4096 + (uint64_t)s->cmdq_rptr * 4096, head, sizeof(head), false)) {
            return;
        }
        uint32_t pages = g32(head, 40), len = g32(head, 56), fn = g32(head, 60);
        if (!pages || pages > 16 || len < 32 || len + 48 > pages * 4096) {
            say(s, "bad element: pages %u length %u", pages, len);
            s->stage = 5;
            return;
        }
        g_autofree uint8_t *m = g_malloc(pages * 4096);
        for (uint32_t i = 0; i < pages; i++) {
            if (!dma(s, s->cmdq + 4096 + (uint64_t)((s->cmdq_rptr + i) % s->cmdq_n) * 4096,
                     m + i * 4096, 4096, false)) {
                return;
            }
        }
        uint64_t sum = 0;
        for (uint32_t i = 0; i < pages * 4096; i += 8) {
            sum ^= g64(m, i);
        }
        if (((uint32_t)(sum >> 32) ^ (uint32_t)sum) || g32(m, 36) != s->seq_in ||
            g32(m, 48) != 0x03000000 || g32(m, 52) != 0x43505256) {
            say(s, "bad element: checksum, sequence or signature (seq %u, wanted %u)", g32(m, 36), s->seq_in);
            s->stage = 5;
            return;
        }
        s->seq_in++;
        s->cmdq_rptr = (s->cmdq_rptr + pages) % s->cmdq_n;
        uint32_t r = cpu_to_le32(s->cmdq_rptr);
        /* our read index lives in the other queue's page */
        uint32_t rx;
        dma(s, s->cmdq + A_TX_O_RXHDR, &rx, 4, false);
        dma(s, s->statq + le32_to_cpu(rx), &r, 4, true);

        /* a long message comes in pieces: the first carries the function, the
         * rest are continuation records. every piece but the last is full */
        static uint32_t big_fn;
        uint32_t pay = len - 32;
        bool full = pay == MSG_MAX - 48 - 32;
        if (fn != A_FN_CONTINUATION) {
            big_fn = fn;
            s->msg_len = 0;
        }
        if (s->msg_len + pay > 1 * MiB) {
            s->stage = 5;
            return;
        }
        memcpy(s->msg + s->msg_len, m + 80, pay);
        s->msg_len += pay;
        if (full && fn != A_FN_CONTINUATION && big_fn == A_FN_CONTROL &&
            g32(s->msg, A_CTRL_PSIZE) + A_CTRL_PARAMS > s->msg_len) {
            continue;
        }
        if (fn == A_FN_CONTINUATION && big_fn == A_FN_CONTROL &&
            g32(s->msg, A_CTRL_PSIZE) + A_CTRL_PARAMS > s->msg_len) {
            continue;
        }
        s->n_msg++;
        if (faulty(s, "gsp-stop") && s->n_msg >= s->after) {
            say(s, "fault: the gsp stops at message %u (function %u)", s->n_msg, big_fn);
            s->stage = 5;
            return;
        }
        rpc_handle(s, big_fn, s->msg, s->msg_len);
    }
}

/* the gsp image is a three level table of 4k pages in system memory */
static bool read_radix3(Gb205 *s, uint64_t lvl0, uint64_t size)
{
    uint64_t pages = DIV_ROUND_UP(size, 4096), l1, seen = 0;
    g_autofree uint64_t *a = g_malloc(4096), *b = g_malloc(4096);
    uint8_t pg[4096];
    uint32_t sum = 0;

    if (!dma(s, lvl0, &l1, 8, false) || !dma(s, le64_to_cpu(l1), a, 4096, false)) {
        return false;
    }
    for (int i = 0; i < 512 && seen < pages; i++) {
        if (!dma(s, le64_to_cpu(a[i]), b, 4096, false)) {
            return false;
        }
        for (int j = 0; j < 512 && seen < pages; j++, seen++) {
            if (!dma(s, le64_to_cpu(b[j]), pg, 4096, false)) {
                return false;
            }
            uint32_t k = MIN(size - seen * 4096, 4096);
            for (uint32_t q = 0; q < k; q++) {
                sum = sum * 31 + pg[q];
            }
        }
    }
    say(s, "gsp image: %" PRIu64 " bytes, sum %08x", size, sum);
    return seen == pages;
}

static bool boot_rm(Gb205 *s)
{
    uint8_t args[256], wpr[A_WPR_SIZE], lib[A_LIBOS_SIZE], rm[64], tx[A_TXHDR_SIZE];

    if (!dma(s, s->fmc_args, args, sizeof(args), false)) {
        return false;
    }
    s->wpr = g64(args, A_FMC_GSPRM_DESC);
    s->libos = g64(args, A_FMC_BOOT_ARGS);
    if (!dma(s, s->wpr, wpr, sizeof(wpr), false)) {
        return false;
    }
    if (g32(wpr, A_WPR_O_MAGIC) != (uint32_t)A_WPR_MAGIC_LO ||
        g32(wpr, A_WPR_O_MAGIC + 4) != (uint32_t)A_WPR_MAGIC_HI ||
        g64(wpr, A_WPR_O_REVISION) != A_WPR_REVISION) {
        say(s, "bad firmware description");
        return false;
    }
    if (!read_radix3(s, g64(wpr, A_WPR_O_RADIX3), g64(wpr, A_WPR_O_ELF_SIZE))) {
        return false;
    }
    uint64_t want = 0;
    for (const char *c = "RMARGS"; *c; c++) {
        want = want << 8 | (uint8_t)*c;
    }
    s->rmargs = 0;
    for (int i = 0; i < 8; i++) {
        if (!dma(s, s->libos + i * A_LIBOS_SIZE, lib, sizeof(lib), false)) {
            return false;
        }
        if (g64(lib, A_LIBOS_O_ID8) == want) {
            s->rmargs = g64(lib, A_LIBOS_O_PA);
        }
    }
    if (!s->rmargs || !dma(s, s->rmargs, rm, sizeof(rm), false)) {
        say(s, "no RMARGS region");
        return false;
    }
    s->shm = g64(rm, A_RMARGS_SHM);
    s->cmdq = s->shm + g64(rm, A_RMARGS_CMDQ);
    s->statq = s->shm + g64(rm, A_RMARGS_STATQ);
    if (!dma(s, s->cmdq, tx, sizeof(tx), false)) {
        return false;
    }
    s->cmdq_n = g32(tx, A_TX_O_MSGCOUNT);
    if (g32(tx, A_TX_O_MSGSIZE) != 4096 || !s->cmdq_n || s->cmdq_n > 1024) {
        say(s, "bad command queue head");
        return false;
    }
    /* our own queue head, as the firmware writes it. the copy holds the driver's write
     * pointer (two commands wait already): left in, the driver sees two empty messages until
     * the first real one lands, and sizes its buffer from an empty one. */
    p32(tx, A_TX_O_WPTR, 0);
    uint32_t rx = g32(tx, A_TX_O_RXHDR);
    dma(s, s->statq, tx, sizeof(tx), true);
    (void)rx;
    s->cmdq_rptr = s->statq_wptr = s->stat_seq = s->seq_in = 0;
    return true;
}

static void boot_step(void *opaque)
{
    Gb205 *s = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);

    if (s->stage == 1) {
        if (faulty(s, "fmc-error")) {
            say(s, "fault: the boot code reports an error");
            s->reg[(GSP + 0x40) / 4] = 0x0000002a;
            s->reg[(GSP + 0x44) / 4] = 0;
            s->stage = 5;
            return;
        }
        s->reg[(GSP + 0x40) / 4] = 0;
        s->reg[(GSP + 0xf4) / 4] = 0;
        s->reg[(GSP + 0x1388) / 4] = 0x80;
        s->stage = 2;
        say(s, "boot code up, register lock released");
        timer_mod(s->boot, now + 30);
    } else if (s->stage == 2) {
        if (!boot_rm(s)) {
            s->stage = 5;
            return;
        }
        if (faulty(s, "gsp-silent")) {
            say(s, "fault: the gsp never says it is ready");
            s->stage = 5;
            return;
        }
        s->stage = 3;
        rpc_run(s);
        if (s->stage == 3) {
            stat_push(s, A_FN_EVENT_INIT_DONE, 0, (const uint8_t *)"\0\0\0\0", 4);
            say(s, "resource manager ready");
        }
        if (faulty(s, "stray-dma")) {
            uint64_t bad = 0x01000000;
            uint32_t v = 0x4b4b4b4b;
            bool ok = dma(s, bad, &v, 4, true);
            say(s, "fault: stray write to 0x%" PRIx64 " %s", bad, ok ? "WENT THROUGH" : "was blocked");
        }
    }
}

static void fsp_command(Gb205 *s)
{
    uint8_t *m = s->emem, r[20];
    uint32_t n = s->reg[0x8f2c04 / 4] + 4, err = 0;
    const uint32_t cot = 2 + 2 + 8 + 8 + 4 + 8 + 4 + 48 + 384 + 384 + 8;
    uint64_t img;
    uint8_t pg[4096];

    s->reg[0x8f2c04 / 4] = 0;    /* consumed */
    if (faulty(s, "fsp-dead")) {
        say(s, "fault: the fsp does not answer");
        return;
    }
    if (n != 8 + cot || (g32(m, 0) >> 30) != 3 ||
        g32(m, 4) != (0x7eu | 0x10de << 8 | 0x14u << 24) ||
        lduw_le_p(m + 8) != 2 || lduw_le_p(m + 10) != cot) {
        say(s, "fsp: bad packet (%u bytes, head %08x %08x)", n, g32(m, 0), g32(m, 4));
        err = 1;
    } else {
        img = g64(m, 12);
        s->fmc_args = g64(m, 8 + cot - 8);
        bool blank = true;
        if (!dma(s, img, pg, sizeof(pg), false)) {
            err = 2;
        }
        for (int i = 0; i < 48; i++) {
            blank &= m[8 + 36 + i] == 0;
        }
        if (blank) {
            err = 3;             /* no hash */
        }
        if (faulty(s, "fsp-error")) {
            err = 0x1234;
        }
        say(s, "fsp: boot packet, code at 0x%" PRIx64 " arguments 0x%" PRIx64 " -> %u", img, s->fmc_args, err);
    }
    p32(r, 0, 3u << 30);
    p32(r, 4, 0x7eu | 0x10de << 8 | 0x15u << 24);
    p32(r, 8, 0);
    p32(r, 12, 0x14);
    p32(r, 16, err);
    memcpy(s->emem, r, sizeof(r));
    s->reg[0x8f2c80 / 4] = 0;
    s->reg[0x8f2c84 / 4] = sizeof(r) - 4;
    if (!err) {
        s->stage = 1;
        s->reg[(GSP + 0x40) / 4] = 0xbadf4100;
        s->reg[(GSP + 0xf4) / 4] = 1u << 13;
        timer_mod(s->boot, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 15);
    }
}

/* channels */
static uint64_t chan_pd(Gb205 *s, Chan *c)
{
    Obj *v = obj_find(s, c->client, c->vas);
    return v ? v->pd : 0;
}

#define CE(o) c->ce[(o) / 4]

/* where byte x of row y lives in a block linear picture. r is the BLOCK_SIZE register, then come width,
 * height, depth and layer. blocks and gobs (64 bytes x 8 rows) are placed as on the card, the bytes
 * inside a gob are left in plain order: a picture that went in through this engine comes out right,
 * one that a shader would have drawn is not modelled anyway. */
static uint64_t tiled(Chan *c, uint32_t r, uint32_t width, uint32_t x, uint32_t y)
{
    uint32_t bs = CE(r), bw = bs & 0xf, bh = (bs >> 4) & 0xf, bd = (bs >> 8) & 0xf, z = CE(r + 0x10);
    uint64_t gob = 512, block = gob << (bw + bh + bd);
    uint32_t gx = x / 64, gy = y / 8;
    uint64_t across = DIV_ROUND_UP(width, 64u << bw), down = DIV_ROUND_UP(CE(r + 8), 8u << bh);
    uint64_t n = (uint64_t)(z >> bd) * across * down + (uint64_t)(gy >> bh) * across + (gx >> bw);
    uint64_t in_block = ((uint64_t)(z & ((1u << bd) - 1)) << (bw + bh)) +
                        ((uint64_t)(gy & ((1u << bh) - 1)) << bw) + (gx & ((1u << bw) - 1));
    return n * block + in_block * gob + (y % 8) * 64 + x % 64;
}

static bool copy(Gb205 *s, int id, Chan *c, uint32_t l)
{
    uint64_t in = (uint64_t)(CE(0x400) & 0x1ffffff) << 32 | CE(0x404);
    uint64_t out = (uint64_t)(CE(0x408) & 0x1ffffff) << 32 | CE(0x40c);
    uint32_t pi = CE(0x410), po = CE(0x414), w = CE(0x418), h = (l & 0x200) ? CE(0x41c) : 1;
    uint64_t pd = chan_pd(s, c), bad = 0;

    if (l & 3) {
        s->n_copy++;
        if (faulty(s, "chan-hang") && s->n_copy == s->after) {
            say(s, "fault: copy %u never ends", s->n_copy);
            c->dead = true;
            s->rc_chid = id;
            s->rc_va = in;
            timer_mod(s->rc, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 10000);
            return false;
        }
        if (faulty(s, "chan-mute") && s->n_copy == s->after) {
            say(s, "fault: copy %u never ends", s->n_copy);
            c->dead = true;
            return false;
        }
        if (faulty(s, "chan-fault") && s->n_copy == s->after) {
            post_rc(s, id, in, "fault: injected");
            return false;
        }
        if ((l & 0x180) == 0x180 && (l & 0x400) && !(l & 0x3000)) {
            /* fill or swizzle: each component is a source one, a constant or untouched */
            uint32_t rc = CE(0x708), cs = ((rc >> 16) & 3) + 1, ns = ((rc >> 20) & 3) + 1, nd = ((rc >> 24) & 3) + 1;
            uint8_t sb[16], db[16];
            for (uint32_t y = 0; y < h; y++) {
                for (uint32_t x = 0; x < w; x++) {
                    uint64_t sa = in + (uint64_t)y * pi + (uint64_t)x * cs * ns, da = out + (uint64_t)y * po + (uint64_t)x * cs * nd;
                    bool need = false, keep = false;
                    for (uint32_t k = 0; k < nd; k++) {
                        uint32_t from = (rc >> (k * 4)) & 7;
                        need |= from < 4;
                        keep |= from == 6;
                    }
                    if ((need && !va_rw(s, pd, 0, sa, sb, cs * ns, false, &bad)) ||
                        (keep && !va_rw(s, pd, 0, da, db, cs * nd, false, &bad))) {
                        post_rc(s, id, bad, "fill hit an unmapped page");
                        return false;
                    }
                    for (uint32_t k = 0; k < nd; k++) {
                        uint32_t from = (rc >> (k * 4)) & 7, c32 = cpu_to_le32(CE(from == 5 ? 0x704 : 0x700));
                        if (from < 4) {
                            memcpy(db + k * cs, sb + from * cs, cs);
                        } else if (from < 6) {
                            memcpy(db + k * cs, &c32, cs);
                        }
                    }
                    if (!va_rw(s, pd, 0, da, db, cs * nd, true, &bad)) {
                        post_rc(s, id, bad, "fill hit an unmapped page");
                        return false;
                    }
                }
            }
            s->copied += (uint64_t)w * h * cs * nd;
            goto done;
        }
        if ((l & 0x180) != 0x180 && !(l & 0x3000)) {
            /* tiled on one side or both. with a remap the units are pixels, else bytes */
            uint32_t rc = CE(0x708), cs = 1, ns = 1, nd = 1;
            if (l & 0x400) {
                cs = ((rc >> 16) & 3) + 1;
                ns = ((rc >> 20) & 3) + 1;
                nd = ((rc >> 24) & 3) + 1;
            }
            uint32_t es = cs * ns, ed = cs * nd;
            if (s->n_tiled++ < 4) {
                say(s, "tiled copy: launch 0x%x remap 0x%x line %u x %u, src block 0x%x %u x %u, dst block 0x%x %u x %u",
                    l, rc, w, h, CE(0x728), CE(0x72c), CE(0x730), CE(0x70c), CE(0x710), CE(0x714));
            }
            for (uint32_t y = 0; y < h; y++) {
                for (uint32_t x = 0; x < w; x++) {
                    uint8_t sb[16], db[16];
                    uint64_t sa = (l & 0x80) ? in + (uint64_t)y * pi + (uint64_t)x * es
                                             : in + tiled(c, 0x728, CE(0x72c) * es, (CE(0x744) + x) * es, CE(0x748) + y);
                    uint64_t da = (l & 0x100) ? out + (uint64_t)y * po + (uint64_t)x * ed
                                              : out + tiled(c, 0x70c, CE(0x710) * ed, (CE(0x74c) + x) * ed, CE(0x750) + y);
                    if (!va_rw(s, pd, 0, sa, sb, es, false, &bad) ||
                        ((l & 0x400) && !va_rw(s, pd, 0, da, db, ed, false, &bad))) {
                        post_rc(s, id, bad, "tiled copy hit an unmapped page");
                        return false;
                    }
                    if (l & 0x400) {
                        for (uint32_t k = 0; k < nd; k++) {
                            uint32_t from = (rc >> (k * 4)) & 7, c32 = cpu_to_le32(CE(from == 5 ? 0x704 : 0x700));
                            if (from < 4) {
                                memcpy(db + k * cs, sb + from * cs, cs);
                            } else if (from < 6) {
                                memcpy(db + k * cs, &c32, cs);
                            }
                        }
                    } else {
                        db[0] = sb[0];
                    }
                    if (!va_rw(s, pd, 0, da, db, ed, true, &bad)) {
                        post_rc(s, id, bad, "tiled copy hit an unmapped page");
                        return false;
                    }
                }
            }
            s->copied += (uint64_t)w * h * ed;
            goto done;
        }
        if ((l & 0x180) != 0x180 || (l & 0x3400)) {
            post_rc(s, id, in, "copy layout is not modelled");
            return false;
        }
        g_autofree uint8_t *b = g_malloc(MAX(w, 1));
        for (uint32_t i = 0; i < h; i++) {
            if (!va_rw(s, pd, 0, in + (uint64_t)i * pi, b, w, false, &bad) ||
                !va_rw(s, pd, 0, out + (uint64_t)i * po, b, w, true, &bad)) {
                post_rc(s, id, bad, "copy hit an unmapped page");
                return false;
            }
        }
        s->copied += (uint64_t)w * h;
    }
done:
    if ((l >> 3) & 3) {
        uint64_t va = (uint64_t)(CE(0x240) & 0x1ffffff) << 32 | CE(0x244);
        uint32_t v = cpu_to_le32(CE(0x248));
        s->n_sem++;
        if (!va_rw(s, pd, 0, va, &v, 4, true, &bad)) {
            post_rc(s, id, bad, "copy semaphore page is not mapped");
            return false;
        }
    }
    if ((l >> 5) & 3) {
        irq_raise(s, VEC_NONSTALL + (c->engine == A_NV2080_ENG_GR0 ? 0 : c->engine - A_NV2080_ENG_COPY0 - 4 + 1));
    }
    return true;
}

/* false: stop here, waiting on a semaphore or dead */
static bool method(Gb205 *s, int id, Chan *c, uint32_t subc, uint32_t m, uint32_t v)
{
    uint64_t pd = chan_pd(s, c), bad = 0;

    if (m == 0) {
        c->cls[subc] = v & 0xffff;
        return true;
    }
    if (m < 0x100) {
        c->host[m / 4] = v;
        if (m == 0x6c) {
            uint64_t va = (uint64_t)c->host[0x60 / 4] << 32 | c->host[0x5c / 4];
            uint32_t want = c->host[0x64 / 4], cur;
            if ((v & 7) == 1) {
                uint8_t w[16] = { 0 };
                p32(w, 0, want);
                uint32_t n = v & (1u << 24) ? 8 : 4;
                p32(w, 4, c->host[0x68 / 4]);
                if (v & (1u << 25)) {
                    p64(w, 8, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
                    n = 16;
                }
                s->n_sem++;
                if (!va_rw(s, pd, 0, va, w, n, true, &bad)) {
                    post_rc(s, id, bad, "semaphore page is not mapped");
                    return false;
                }
            } else {
                if (!va_rw(s, pd, 0, va, &cur, 4, false, &bad)) {
                    post_rc(s, id, bad, "semaphore page is not mapped");
                    return false;
                }
                cur = le32_to_cpu(cur);
                bool ok = (v & 7) == 0 ? cur == want :
                          (v & 7) == 2 ? cur >= want : (int32_t)(cur - want) >= 0;
                if (!ok) {
                    c->waiting = true;
                    return false;
                }
            }
        } else if (m == 0x20) {
            irq_raise(s, VEC_NONSTALL + (c->engine == A_NV2080_ENG_GR0 ? 0 : c->engine - A_NV2080_ENG_COPY0 - 4 + 1));
        }
        return true;
    }
    if (c->cls[subc] == (A_CLS_COPY & 0xffff)) {
        if (m < 0x800) {
            c->ce[m / 4] = v;
        }
        return m != 0x300 || copy(s, id, c, v);
    }
    s->n_3d++;
    return true;
}

static void chan_run(Gb205 *s, int id)
{
    Chan *c = &s->ch[id];
    uint64_t pd = chan_pd(s, c), bad = 0;
    uint32_t put, budget = 100000;

    c->waiting = false;
    while (c->used && c->on && !c->dead && budget--) {
        if (!c->pb_words) {
            uint32_t e[2];
            if (!phys(s, AP_VID, c->userd + 0x8c, &put, 4, false)) {
                return;
            }
            put = le32_to_cpu(put);
            if (put == c->get) {
                return;
            }
            if (put >= c->entries || !va_rw(s, pd, 0, c->gpfifo + c->get * 8ull, e, 8, false, &bad)) {
                post_rc(s, id, bad, "bad fifo entry");
                return;
            }
            e[0] = le32_to_cpu(e[0]);
            e[1] = le32_to_cpu(e[1]);
            c->pb_va = (uint64_t)(e[1] & 0xff) << 32 | (e[0] & ~3u);
            c->pb_words = (e[1] >> 10) & 0x1fffff;
            c->get = (c->get + 1) % c->entries;
            c->left = 0;
        }
        while (c->pb_words) {
            uint32_t w;
            if (!va_rw(s, pd, 0, c->pb_va, &w, 4, false, &bad)) {
                post_rc(s, id, bad, "command page is not mapped");
                return;
            }
            w = le32_to_cpu(w);
            bool go = true;
            if (c->left) {
                go = method(s, id, c, c->subc, c->mthd, w);
                if (!go && c->waiting) {
                    return;      /* the same word again later */
                }
                c->left--;
                if (c->mode == 1 || c->mode == 5) {
                    c->mthd += 4;
                    if (c->mode == 5) {
                        c->mode = 3;
                    }
                }
            } else {
                c->mode = w >> 29;
                c->subc = (w >> 13) & 7;
                c->mthd = (w & 0xfff) << 2;
                if (c->mode == 4) {
                    go = method(s, id, c, c->subc, c->mthd, (w >> 16) & 0x1fff);
                } else if (c->mode == 1 || c->mode == 3 || c->mode == 5) {
                    c->left = (w >> 16) & 0x1fff;
                } else if (w) {
                    post_rc(s, id, c->pb_va, "bad command word");
                    return;
                }
            }
            c->pb_va += 4;
            c->pb_words--;
            if (!go) {
                return;
            }
        }
        uint32_t g = cpu_to_le32(c->get);
        phys(s, AP_VID, c->userd + 0x88, &g, 4, true);
    }
}

static void run_all(void *opaque)
{
    Gb205 *s = opaque;
    bool again = false;

    if (s->stage != 3) {
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(s->ch); i++) {
        if (s->ch[i].used) {
            chan_run(s, i);
            again |= s->ch[i].waiting;
        }
    }
    if (again) {
        timer_mod_ns(s->run, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 200000);
    }
}

/* registers */
static uint64_t bar0_read(void *opaque, hwaddr a, unsigned size)
{
    Gb205 *s = opaque;
    uint32_t v = 0;

    if (a >= 0x700000 && a < 0x800000) {
        uint64_t p = ((uint64_t)(s->reg[0x10fd40 / 4] & 0x3fffff) << 16) + (a - 0x700000);
        return phys(s, AP_VID, p, &v, size, false) ? le32_to_cpu(v) : 0xffffffff;
    }
    if (a >= 0x92000 && a < 0x93000) {
        return pci_default_read_config(&s->pdev, a - 0x92000, size);
    }
    v = s->reg[a / 4];
    switch (a & ~3ull) {
    case 0x0:      v = 0x1b5000a1; break;
    case 0x4:      v = 0; break;
    case 0x9400:   v = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) & 0xffffffe0; break;
    case 0x9410:   v = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >> 32; break;
    case 0x101000: v = 0; break;
    /* head timings the firmware left: only with lit=N (N = 9: unreadable) */
    case 0x68a064 ... 0x68a064 + 7 * 0x800:
        if (((a & ~3ull) - 0x68a064) % 0x800 == 0) {
            v = s->lit == 9 ? 0xbadf5040 : s->lit && ((a & ~3ull) - 0x68a064) / 0x800 == s->lit - 1 ? 0x06a00a00 : 0;
        }
        break;
    case 0x1040d8: v = 0xf; break;
    case 0x1183a4: v = s->vram_mb; break;
    case 0x10f800: case 0x10f804: v = 0; break;
    case 0xad00bc: v = 0xff; break;
    case 0xb830b0: v &= 0x7fffffff; break;
    case 0x8f2ac4:
        v = s->emem_ptr + 4 <= EMEM_SIZE ? g32(s->emem, s->emem_ptr) : 0;
        s->emem_ptr += 4;
        break;
    case GSP + 0x1528: case GSP + 0x152c: v = 0x40; break;
    case VFN + 0x1600:
        v = 0;
        for (int i = 0; i < 8; i++) {
            if (s->leaf[i] & s->leaf_en[i]) {
                v |= 1u << (i / 2);
            }
        }
        break;
    default:
        if (a >= VFN + 0x1000 && a < VFN + 0x1020) {
            v = s->leaf[(a - VFN - 0x1000) / 4];
        } else if (!(s->known[a / 32] & (1u << (a / 4 % 8)))) {
            s->known[a / 32] |= 1u << (a / 4 % 8);
            say(s, "unknown register read 0x%06" HWADDR_PRIx, a);
        }
    }
    return size == 4 ? v : (v >> ((a & 3) * 8)) & ((1u << (size * 8)) - 1);
}

static void bar0_write(void *opaque, hwaddr a, uint64_t val, unsigned size)
{
    Gb205 *s = opaque;
    uint32_t v = val;

    if (a >= 0x700000 && a < 0x800000) {
        uint64_t p = ((uint64_t)(s->reg[0x10fd40 / 4] & 0x3fffff) << 16) + (a - 0x700000);
        v = cpu_to_le32(v);
        phys(s, AP_VID, p, &v, size, true);
        return;
    }
    if (a >= 0x92000 && a < 0x93000) {
        return;                  /* the mirror is read only here */
    }
    if (size != 4) {
        return;
    }
    if (a >= VFN + 0x1000 && a < VFN + 0x1020) {
        s->leaf[(a - VFN - 0x1000) / 4] &= ~v;
        irq_update(s);
        return;
    }
    if (a >= VFN + 0x1200 && a < VFN + 0x1220) {
        s->leaf_en[(a - VFN - 0x1200) / 4] |= v;
        irq_update(s);
        return;
    }
    if (a >= VFN + 0x1400 && a < VFN + 0x1420) {
        s->leaf_en[(a - VFN - 0x1400) / 4] &= ~v;
        irq_update(s);
        return;
    }
    switch (a) {
    case VFN + 0x1608:
        s->armed = true;
        irq_update(s);
        return;
    case VFN + 0x1610:
        s->armed = false;
        irq_update(s);
        return;
    case DOORBELL: {
        uint32_t id = v & 0xffff;
        if (!(v & 1u << 30) || id >= ARRAY_SIZE(s->ch) || !s->ch[id].used) {
            say(s, "doorbell 0x%08x: no such channel", v);
            return;
        }
        timer_mod_ns(s->run, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 5000);
        return;
    }
    case GSP + 0x004:
        s->reg[(GSP + 0x8) / 4] &= ~v;
        // clearing the gsp cause clears its leaf bit too: a message that arrived
        // during the handler has its own stat_push pending and must not leave a
        // stale leaf that triggers one stat=0 interrupt and blocks leaf 4.
        if ((v & 0x40) && !(s->reg[(GSP + 0x8) / 4] & 0x40)) {
            s->leaf[VEC_GSP / 32] &= ~(1u << (VEC_GSP % 32));
            irq_update(s);
        }
        return;
    case GSP + 0x3e8:            /* ask again for what is still pending */
        if (s->reg[(GSP + 0x8) / 4]) {
            irq_raise(s, VEC_GSP);
        }
        return;
    case GSP + 0xc00:
        timer_mod_ns(s->rpc, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20000);
        return;
    case 0x8f2ac0:
        s->emem_ptr = v & 0xffff;
        break;
    case 0x8f2ac4:
        if (s->emem_ptr + 4 <= EMEM_SIZE) {
            p32(s->emem, s->emem_ptr, v);
        }
        s->emem_ptr += 4;
        return;
    case 0x8f2c00:
        s->reg[a / 4] = v;
        if (s->reg[0x8f2c04 / 4]) {
            fsp_command(s);
        }
        return;
    }
    s->known[a / 32] |= 1u << (a / 4 % 8);
    s->reg[a / 4] = v;
}

static const MemoryRegionOps bar0_ops = {
    .read = bar0_read, .write = bar0_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static uint64_t win_read(Gb205 *s, uint64_t pd, uint64_t e0, hwaddr a, unsigned size)
{
    uint64_t v = 0;
    if ((!pd && !e0) || !va_rw(s, pd, e0, a, &v, size, false, NULL)) {
        return ~0ull;
    }
    return le64_to_cpu(v);
}

static uint64_t bar1_read(void *o, hwaddr a, unsigned n)
{
    Gb205 *s = o;
    return win_read(s, s->bar1_pd, 0, a, n);
}

static void bar1_write(void *o, hwaddr a, uint64_t v, unsigned n)
{
    Gb205 *s = o;
    v = cpu_to_le64(v);
    if (!s->bar1_pd || !va_rw(s, s->bar1_pd, 0, a, &v, n, true, NULL)) {
        say(s, "bar1 write to unmapped 0x%" HWADDR_PRIx, a);
    }
}

static uint64_t bar2_read(void *o, hwaddr a, unsigned n)
{
    Gb205 *s = o;
    return win_read(s, 0, s->bar2_entry, a, n);
}

static void bar2_write(void *o, hwaddr a, uint64_t v, unsigned n)
{
    Gb205 *s = o;
    v = cpu_to_le64(v);
    if (!s->bar2_entry || !va_rw(s, 0, s->bar2_entry, a, &v, n, true, NULL)) {
        say(s, "bar2 write to unmapped 0x%" HWADDR_PRIx, a);
    }
}

static const MemoryRegionOps bar1_ops = {
    .read = bar1_read, .write = bar1_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static const MemoryRegionOps bar2_ops = {
    .read = bar2_read, .write = bar2_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static void gb205_reset(DeviceState *d)
{
    Gb205 *s = GB205(d);

    if (s->stage) {
        say(s, "reset in stage %d", s->stage);
    }
    timer_del(s->boot);
    timer_del(s->rpc);
    timer_del(s->run);
    timer_del(s->rc);
    s->rc_chid = -1;
    s->stage = 0;
    s->armed = s->level = false;
    s->bar1_pd = s->bar2_entry = 0;
    memset(s->leaf, 0, sizeof(s->leaf));
    memset(s->leaf_en, 0, sizeof(s->leaf_en));
    memset(s->ch, 0, sizeof(s->ch));
    madvise(s->reg, BAR0_SIZE, MADV_DONTNEED);
    g_array_set_size(s->objs, 0);
    obj_add(s, H_CLIENT, 0, H_CLIENT, A_CLS_ROOT);
    obj_add(s, H_CLIENT, H_CLIENT, H_DEVICE, A_CLS_DEVICE);
    obj_add(s, H_CLIENT, H_DEVICE, H_SUBDEV, A_CLS_SUBDEVICE);
}

static void *big(size_t n)
{
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

static void gb205_realize(PCIDevice *pdev, Error **errp)
{
    Gb205 *s = GB205(pdev);

    s->vram_size = (uint64_t)s->vram_mb * MiB;
    s->reg = big(BAR0_SIZE);
    s->vram = big(s->vram_size);
    s->known = g_malloc0(BAR0_SIZE / 32);
    s->msg = g_malloc0(2 * MiB);
    if (!s->reg || !s->vram || s->vram_mb < 256) {
        error_setg(errp, "gb205: no memory, or vram below 256");
        return;
    }
    if (s->logname) {
        s->log = fopen(s->logname, "w");
    }
    s->objs = g_array_new(FALSE, TRUE, sizeof(Obj));
    s->rc_chid = -1;
    s->boot = timer_new_ms(QEMU_CLOCK_VIRTUAL, boot_step, s);
    s->rpc = timer_new_ns(QEMU_CLOCK_VIRTUAL, rpc_run, s);
    s->run = timer_new_ns(QEMU_CLOCK_VIRTUAL, run_all, s);
    s->rc = timer_new_ms(QEMU_CLOCK_VIRTUAL, rc_fire, s);
    pci_config_set_interrupt_pin(pdev->config, 1);
    if (pci_pm_init(pdev, 0x60, errp) < 0 || msi_init(pdev, 0x68, 1, true, false, errp) < 0) {
        return;
    }
    if (pci_bus_is_express(pci_get_bus(pdev))) {
        pcie_endpoint_cap_init(pdev, 0x78);
    }
    memory_region_init_io(&s->bar0, OBJECT(s), &bar0_ops, s, "gb205-regs", BAR0_SIZE);
    memory_region_init_io(&s->bar1, OBJECT(s), &bar1_ops, s, "gb205-vram", BAR1_SIZE);
    memory_region_init_io(&s->bar2, OBJECT(s), &bar2_ops, s, "gb205-inst", BAR2_SIZE);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar0);
    pci_register_bar(pdev, 1, PCI_BASE_ADDRESS_MEM_TYPE_64 | PCI_BASE_ADDRESS_MEM_PREFETCH, &s->bar1);
    pci_register_bar(pdev, 3, PCI_BASE_ADDRESS_MEM_TYPE_64 | PCI_BASE_ADDRESS_MEM_PREFETCH, &s->bar2);
}

static const Property gb205_props[] = {
    DEFINE_PROP_UINT32("vram", Gb205, vram_mb, 1024),
    DEFINE_PROP_UINT32("after", Gb205, after, 1),
    DEFINE_PROP_UINT32("lit", Gb205, lit, 0),
    DEFINE_PROP_STRING("fault", Gb205, fault),
    DEFINE_PROP_STRING("log", Gb205, logname),
};

static void gb205_init(Object *o)
{
    PCI_DEVICE(o)->cap_present |= QEMU_PCI_CAP_EXPRESS;
}

static void gb205_class_init(ObjectClass *c, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(c);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(c);

    k->realize = gb205_realize;
    k->vendor_id = 0x10de;
    k->device_id = 0x2f58;
    k->revision = 0xa1;
    k->class_id = PCI_CLASS_DISPLAY_VGA;
    device_class_set_legacy_reset(dc, gb205_reset);
    device_class_set_props(dc, gb205_props);
}

static const TypeInfo gb205_info = {
    .name = TYPE_GB205,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(Gb205),
    .instance_init = gb205_init,
    .class_init = gb205_class_init,
    .interfaces = (InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { }
    },
};

static void gb205_types(void)
{
    type_register_static(&gb205_info);
}
type_init(gb205_types)
