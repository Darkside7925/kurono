// usb bridge: one device of the native xhci driver, driven by a kld
// container's usbcore (btusb or uvc). the container's syscalls only queue
// work; everything that touches the controller runs in USB::PollHID, which
// owns the event ring. up to USB_BRIDGE_DEVS devices can be lent at once.
//
#include "usb_bridge.h"
#include "usb.h"
#include "../kernel/kimage.h"
#include "../kernel/pmm.h"
#include "../linux/uaccess.h"
#include "../proc/spinlock.h"
#include "serial.h"
#include "timer.h"

namespace {

enum SlotState : uint8_t { S_FREE = 0, S_FILLING, S_QUEUED, S_INFLIGHT, S_DONE, S_REAPING };

constexpr int RING_N = 256;

struct Slot {
    volatile uint8_t state;
    uint8_t  kind;
    uint8_t  ep;          // endpoint address, 0x8N = in
    uint8_t  npkt;
    uint8_t  setup[8];
    uint32_t len;
    uint32_t actual;
    int32_t  status;
    uint64_t tag;
    uint64_t seq;         // queue order
    uint64_t trb_phys[3]; // every trb of a control transfer
    uint8_t  trb_count;
    uint32_t attempts;
    uint64_t sent_ms;
    uint64_t retry_at;
    uint8_t* buf;         // pmm block, grown at first big use
    uint32_t cap;
    // isoc packet table: per-packet trb address and result
    uint64_t pkt_trb[USB_BRIDGE_PKTS];
    uint32_t pkt_off[USB_BRIDGE_PKTS];
    uint32_t pkt_len[USB_BRIDGE_PKTS];
    uint32_t pkt_actual[USB_BRIDGE_PKTS];
    int32_t  pkt_status[USB_BRIDGE_PKTS];
    uint8_t  pkt_done[USB_BRIDGE_PKTS];
    uint8_t  pkts_done;
};

struct Ep {
    bool     used;
    uint8_t  addr, dci, type;   // type: 2 bulk, 3 interrupt, 1 isoc
    uint16_t mps;
    xHCI_TRB* ring;             // one page: 255 trbs + link
    int      idx;
    bool     cycle;
    bool     cancel;            // set by a cancel request
    bool     stopped;           // Stop Endpoint completed (teardown)
    bool     recover;           // error event queued for Service recovery
    uint8_t  cancel_tries;      // failed Stop Endpoint retries for a cancel
    uint64_t cancel_next_ms;    // next cancel retry time
};

struct State {
    bool     used;        // opened (or releasing)
    bool     releasing;
    bool     configuring; // stop/drop old endpoints in RunConfig
    bool     ctl_recover; // error event queued for ep0 recovery in Service
    uint64_t as;          // owning container, 0 = free
    int      gid;         // usb device
    int      want;        // USB_BRIDGE_BT / USB_BRIDGE_UVC
    bool     gone;        // unplugged since open
    int      rel_tries;   // bounded teardown attempts
    uint64_t rel_next_ms; // next retry / reset due time
    Slot     slot[USB_BRIDGE_SLOTS];
    Ep       ep[USB_BRIDGE_EPS];
    uint64_t seq;
};

State g_st[USB_BRIDGE_DEVS];
Spinlock g_lock;
volatile int g_service_busy;
uint32_t g_reattach;
uint32_t g_want_vid[2], g_want_pid[2];
bool g_log_fail;
bool g_trace;

// teardown commands are bounded: a dead controller must not hold the input
// poll for the normal 5 s command timeout on every retry.
constexpr uint32_t TEARDOWN_CMD_MS = 100;
constexpr int RELEASE_TRIES = 3;


// test-only teardown memory recorder: holds the frames until TestReleaseHeld
// so a stale controller write is visible without allocator reuse.
struct BtTestRec {
    uint8_t* ptr;
    uint32_t len;
    uint32_t off;
    bool     ring;
    bool     pattern;
    bool     held;
};
static BtTestRec g_bt_rec[USB_BRIDGE_SLOTS + USB_BRIDGE_EPS];
static int g_bt_nrec;
static uint8_t* g_bt_shadow;
static uint32_t g_bt_shadow_cap;
static bool g_bt_hold;
static bool g_bt_ready;
static bool g_bt_no_stop;
static uint32_t g_bt_eps_stopped;
static uint32_t g_bt_slots_returned;
static uint32_t g_bt_arm_as_hi;
static uint32_t g_dbg_unmatched, g_dbg_stalecc, g_dbg_cancel;

// stale transfer events can arrive after Stop/Drop; keep the old ring pages
// out of circulation for a moment so they cannot match a new ring's TRBs.
struct DeferredRing { uint8_t* p; uint64_t at; };
static DeferredRing g_defer[32];
static int g_ndefer;

static void defer_ring(uint8_t* p)
{
    if (!p) return;
    if (g_ndefer >= 32) {
        PMM::FreeBytes(g_defer[0].p, 4096);
        for (int i = 1; i < g_ndefer; i++) g_defer[i - 1] = g_defer[i];
        g_ndefer--;
    }
    g_defer[g_ndefer].p = p;
    g_defer[g_ndefer].at = Timer::GetRealMs64() + 5000;
    g_ndefer++;
}

static void reap_deferred()
{
    uint64_t now = Timer::GetRealMs64();
    int w = 0;
    for (int i = 0; i < g_ndefer; i++) {
        if (now >= g_defer[i].at) PMM::FreeBytes(g_defer[i].p, 4096);
        else g_defer[w++] = g_defer[i];
    }
    g_ndefer = w;
}

static void bt_fill(void* p, uint8_t v, uint32_t n)
{
    uint8_t* b = (uint8_t*)p;
    while (n--) *b++ = v;
}

static BtTestRec* bt_rec_of(uint8_t* p)
{
    for (int i = 0; i < g_bt_nrec; i++)
        if (g_bt_rec[i].ptr == p) return &g_bt_rec[i];
    return nullptr;
}

static void bt_free_bytes(uint8_t* p, uint32_t len)
{
    if (!p) return;
    if (g_bt_hold) {
        BtTestRec* r = bt_rec_of(p);
        if (r) {
            if (!r->pattern && g_bt_shadow && r->off + len <= g_bt_shadow_cap)
                memcpy(g_bt_shadow + r->off, p, len);
            r->held = true;
            return;
        }
    }
    PMM::FreeBytes(p, len);
}

void zero(void* p, uint32_t n) { uint8_t* b = (uint8_t*)p; while (n--) *b++ = 0; }

State* by_as(uint64_t as) {
    for (int i = 0; i < USB_BRIDGE_DEVS; i++)
        if (g_st[i].used && g_st[i].as == as && as) return &g_st[i];
    return nullptr;
}

int state_of(State* st) { return (int)(st - g_st); }

int ep_by_addr(State& st, uint8_t addr) {
    for (int i = 0; i < USB_BRIDGE_EPS; i++)
        if (st.ep[i].used && st.ep[i].addr == addr) return i;
    return -1;
}

int ep_by_dci(State& st, uint8_t dci) {
    for (int i = 0; i < USB_BRIDGE_EPS; i++)
        if (st.ep[i].used && st.ep[i].dci == dci) return i;
    return -1;
}

uint32_t hex_of(const char** p) {
    uint32_t v = 0;
    for (;;) {
        char c = **p;
        if (c >= '0' && c <= '9') v = v * 16 + (c - '0');
        else if (c >= 'a' && c <= 'f') v = v * 16 + (c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = v * 16 + (c - 'A' + 10);
        else return v;
        (*p)++;
    }
}

void parse_dev_flag(const char* cmdline, const char* key, int want) {
    if (!cmdline) return;
    for (const char* p = cmdline; *p; p++) {
        const char* k = key;
        const char* q = p;
        while (*k && *q == *k) { q++; k++; }
        if (*k) continue;
        g_want_vid[want] = hex_of(&q);
        if (*q == ':') { q++; g_want_pid[want] = hex_of(&q); }
        return;
    }
}

void done(Slot& s, int32_t status, uint32_t actual) {
    s.status = status;
    s.actual = actual;
    __atomic_store_n(&s.state, (uint8_t)S_DONE, __ATOMIC_RELEASE);
}

bool matches(int want, const USBDeviceInfo* d, int gid) {
    if (!d || !d->connected) return false;
    if (g_want_vid[want])
        return d->vendor_id == g_want_vid[want] && d->product_id == g_want_pid[want];
    if (want == USB_BRIDGE_BT)
        return d->dev_class == 0xE0 && d->dev_subclass == 0x01;
    // uvc: video class on the device or on an interface (iad devices report ef)
    if (d->dev_class == 0x0E) return true;
    const USBDeviceRuntime* r = USB::GidRuntime(gid);
    return r && r->has_video;
}

// the first connected device of this kind that is not already lent.
bool find_candidate(int want, int* gid_out, int skip_dev) {
    for (int c = 0; c < USB::ControllerCount(); c++) {
        for (int i = 0; i < USB_MAX_DEVICES; i++) {
            int g = c * USB_MAX_DEVICES + i;
            if (g == skip_dev) continue;
            if (!USB::GidValid(g)) continue;
            const USBDeviceInfo* d = USB::GidInfo(g);
            if (!d || !d->connected) continue;
            if (!matches(want, d, g)) continue;
            bool borrowed = false;
            for (int k = 0; k < USB_BRIDGE_DEVS; k++)
                if (g_st[k].used && !g_st[k].gone && g_st[k].as != 0 &&
                    !g_st[k].releasing && g_st[k].gid == g) {
                    borrowed = true;
                    break;
                }
            if (borrowed) continue;
            if (gid_out) *gid_out = g;
            return true;
        }
    }
    return false;
}

uint32_t needed_cap(uint32_t len) {
    uint32_t c = len < 4096 ? 4096 : len;
    c = (c + 4095u) & ~4095u;
    return c > USB_BRIDGE_DATA ? USB_BRIDGE_DATA : c;
}

constexpr int CTL_RETRIES = 3;
constexpr int32_t CTL_TIMEOUT_ERR = -110;
constexpr uint8_t CC_CONTEXT_STATE_ERROR = 19;
constexpr uint8_t CC_STOPPED = 26;
constexpr uint8_t CC_STOPPED_LENGTH_INVALID = 27;
constexpr uint8_t CC_STOPPED_SHORT_PACKET = 28;

bool is_stopped_cc(uint8_t cc) {
    return cc == CC_STOPPED || cc == CC_STOPPED_LENGTH_INVALID || cc == CC_STOPPED_SHORT_PACKET;
}

bool trb_matches(const Slot& s, uint64_t parameter) {
    for (int i = 0; i < s.trb_count && i < 3; i++)
        if ((s.trb_phys[i] & ~0xFull) == (parameter & ~0xFull))
            return true;
    return false;
}

void free_state_mem(State& st) {
    for (int i = 0; i < USB_BRIDGE_SLOTS; i++) {
        Slot& sl = st.slot[i];
        if (sl.buf) {
            uint32_t len = sl.cap;
            if (g_bt_hold) g_bt_slots_returned++;
            bt_free_bytes(sl.buf, len);
            sl.buf = nullptr;
            sl.cap = 0;
        }
        sl.state = S_FREE;
    }
    for (int i = 0; i < USB_BRIDGE_EPS; i++) {
        Ep& ep = st.ep[i];
        if (ep.ring) {
            if (g_bt_hold) bt_free_bytes((uint8_t*)ep.ring, 4096);
            else defer_ring((uint8_t*)ep.ring);
            ep.ring = nullptr;
        }
        ep.used = false;
        ep.cancel = false;
        ep.stopped = false;
    }
}

}  // namespace

void UsbBridge::ParseFlags(const char* cmdline) {
    parse_dev_flag(cmdline, "kurono.bt.usb=", USB_BRIDGE_BT);
    parse_dev_flag(cmdline, "kurono.cam.usb=", USB_BRIDGE_UVC);
    if (cmdline) {
        const char* tk = "kurono.usbbr.trace=1";
        for (const char* p = cmdline; *p; p++) {
            const char* q = p; const char* t = tk;
            while (*t && *q == *t) { q++; t++; }
            if (!*t) { g_trace = true; break; }
        }
        const char* k = "kurono.bttest.nostop=1";
        for (const char* p = cmdline; *p; p++) {
            const char* q = p; const char* t = k;
            while (*t && *q == *t) { q++; t++; }
            if (!*t) { g_bt_no_stop = true; break; }
        }
    }
}

bool UsbBridge::FindCandidate(int want, int* gid, int skip_dev) {
    return find_candidate(want, gid, skip_dev);
}

bool UsbBridge::HaveCandidate(int want) { return find_candidate(want, nullptr, -1); }

int64_t UsbBridge::Open(uint64_t as, uint64_t info_va, int want) {
    if (want != USB_BRIDGE_BT && want != USB_BRIDGE_UVC) return -22;
    int gid;
    if (!find_candidate(want, &gid, -1)) return -19;   // enodev
    const USBDeviceInfo* d = USB::GidInfo(gid);
    const USBDeviceRuntime* r = USB::GidRuntime(gid);
    if (!d || !r) return -19;
    UsbBridgeInfo info;
    info.speed = r->speed;
    info.vendor = d->vendor_id;
    info.product = d->product_id;
    if (UAccess::CopyToUser(info_va, &info, sizeof(info))) return -14;
    SpinLockGuard g(g_lock);
    // only the same device's teardown makes an Open wait; other devices can
    // still be opened while it retries or resets.
    for (int i = 0; i < USB_BRIDGE_DEVS; i++)
        if (g_st[i].used && g_st[i].releasing && g_st[i].gid == gid)
            return -11;   // eagain: this device is still tearing down
    State* pick = nullptr;
    bool was_gone = false;
    for (int i = 0; i < USB_BRIDGE_DEVS; i++)   // a disconnected device's slot is reusable by the replug
        if (g_st[i].used && g_st[i].as == as && g_st[i].gone) { pick = &g_st[i]; was_gone = true; break; }
    if (!pick) for (int i = 0; i < USB_BRIDGE_DEVS; i++)
        if (!g_st[i].used) { pick = &g_st[i]; break; }
    if (!pick) {
        if (g_trace) SerialLogger::Log("[usbbr] open failed -16\r\n");
        return -16;
    }
    uint32_t old_slots = 0;
    if (pick->used) {
        for (int i = 0; i < USB_BRIDGE_SLOTS; i++) if (pick->slot[i].buf) old_slots++;
        free_state_mem(*pick);   // gone device: no controller work left
    }
    zero(pick, sizeof(*pick));
    pick->used = true;
    pick->as = as;
    pick->gid = gid;
    pick->want = want;
    if (was_gone) { __atomic_add_fetch(&g_reattach, 1u, __ATOMIC_SEQ_CST); SerialLogger::Log("[usbbr] device reattached after replug\r\n"); }
    if (g_trace) {
        int states = 0;
        for (int i = 0; i < USB_BRIDGE_DEVS; i++) if (g_st[i].used) states++;
        SerialLogger::Log("[usbbr] open "); SerialLogger::Log(want == USB_BRIDGE_BT ? "bt" : "uvc");
        SerialLogger::Log(" reuse="); SerialLogger::LogDec(was_gone ? 1 : 0);
        SerialLogger::Log(" old_slots="); SerialLogger::LogDec((int)old_slots);
        SerialLogger::Log(" states="); SerialLogger::LogDec(states);
        SerialLogger::Log("\r\n");
    }
    return 0;
}

int64_t UsbBridge::Submit(uint64_t as, uint64_t req_va) {
    UsbBridgeReq rq;
    if (UAccess::CopyFromUser(&rq, req_va, sizeof(rq))) return -14;
    if (rq.kind > UB_SET_ALT || rq.len > USB_BRIDGE_DATA ||
        rq.npkt > USB_BRIDGE_PKTS) return -22;
    bool isoc = rq.kind == UB_ISOCH_IN || rq.kind == UB_ISOCH_OUT;
    if (isoc) {
        if (!rq.npkt || rq.len > USB_BRIDGE_DATA) return -22;
        for (uint32_t i = 0; i < rq.npkt; i++) {
            uint32_t o = rq.pkt[i].offset, l = rq.pkt[i].length;
            if (o > rq.len || l > rq.len - o || l > 65536u) return -22;
        }
    } else if (rq.npkt) return -22;
    int s = -1, b = -1;
    {
        SpinLockGuard g(g_lock);
        State* st = by_as(as);
        if (!st) return -1;
        b = state_of(st);
        if (st->gone) return -19;
        for (int i = 0; i < USB_BRIDGE_SLOTS; i++)
            if (st->slot[i].state == S_FREE) { s = i; break; }
        if (s < 0) return -11;   // eagain: every slot busy
        st->slot[s].state = S_FILLING;
    }
    State& st = g_st[b];
    Slot& sl = st.slot[s];
    uint32_t cap = needed_cap(isoc || rq.kind != UB_CONTROL ? rq.len : rq.len);
    if (cap < 4096) cap = 4096;
    if (!sl.buf || sl.cap < cap) {
        if (sl.buf) PMM::FreeBytes(sl.buf, sl.cap);
        uint32_t nc = cap;
        sl.buf = (uint8_t*)PMM::AllocBytes(nc);
        sl.cap = sl.buf ? nc : 0;
    }
    if (!sl.buf) { __atomic_store_n(&sl.state, (uint8_t)S_FREE, __ATOMIC_RELEASE); return -12; }
    if (rq.len) zero(sl.buf, rq.len);
    sl.kind = rq.kind;
    sl.ep = rq.ep;
    sl.len = rq.len;
    sl.tag = rq.tag;
    sl.npkt = (uint8_t)rq.npkt;
    sl.actual = 0;
    sl.status = 0;
    sl.pkts_done = 0;
    sl.trb_count = 0;
    zero(sl.trb_phys, sizeof(sl.trb_phys));
    sl.attempts = 0;
    sl.sent_ms = 0;
    sl.retry_at = 0;
    for (int i = 0; i < 8; i++) sl.setup[i] = rq.setup[i];
    for (uint32_t i = 0; i < rq.npkt; i++) {
        sl.pkt_off[i] = rq.pkt[i].offset;
        sl.pkt_len[i] = rq.pkt[i].length;
        sl.pkt_actual[i] = 0;
        sl.pkt_status[i] = 0;
        sl.pkt_done[i] = 0;
        sl.pkt_trb[i] = 0;
    }
    bool out = rq.kind == UB_BULK_OUT || rq.kind == UB_ISOCH_OUT ||
               (rq.kind == UB_CONTROL && !(rq.setup[0] & 0x80));
    if (!isoc && out && rq.len && UAccess::CopyFromUser(sl.buf, rq.data_va, rq.len)) {
        __atomic_store_n(&sl.state, (uint8_t)S_FREE, __ATOMIC_RELEASE);
        return -14;
    }
    if (rq.kind == UB_ISOCH_OUT && rq.len &&
        UAccess::CopyFromUser(sl.buf, rq.data_va, rq.len)) {
        __atomic_store_n(&sl.state, (uint8_t)S_FREE, __ATOMIC_RELEASE);
        return -14;
    }
    {
        SpinLockGuard g(g_lock);
        State* cur = by_as(as);
        uint8_t state = __atomic_load_n(&sl.state, __ATOMIC_ACQUIRE);
        if (!cur || cur != &st || st.as != as || st.gone || st.releasing ||
            state != S_FILLING) {
            int rc = (cur == &st && st.as == as && st.gone) ? -19 : -1;
            if (cur == &st && st.as == as && state == S_FILLING)
                __atomic_store_n(&sl.state, (uint8_t)S_FREE, __ATOMIC_RELEASE);
            return rc;
        }
        sl.seq = ++st.seq;
        __atomic_store_n(&sl.state, (uint8_t)S_QUEUED, __ATOMIC_RELEASE);
    }
    return 0;
}

// one completion out: header, packet table, then in data. returns 1, 0 none.
int64_t UsbBridge::Reap(uint64_t as, uint64_t out_va, uint64_t cap) {
    int best = -1, b = -1;
    {
        SpinLockGuard g(g_lock);
        State* st = by_as(as);
        if (!st) return -1;
        b = state_of(st);
        uint64_t seq = ~0ull;
        for (int i = 0; i < USB_BRIDGE_SLOTS; i++)
            if (st->slot[i].state == S_DONE && st->slot[i].seq < seq) {
                seq = st->slot[i].seq;
                best = i;
            }
        if (best >= 0) st->slot[best].state = S_REAPING;
    }
    if (best < 0) return g_st[b].gone ? -19 : 0;
    Slot& s = g_st[b].slot[best];
    bool isoc = s.kind == UB_ISOCH_IN || s.kind == UB_ISOCH_OUT;
    bool in = isoc ? (s.kind == UB_ISOCH_IN) :
              (s.kind == UB_INTR_IN || s.kind == UB_BULK_IN ||
               (s.kind == UB_CONTROL && (s.setup[0] & 0x80)));
    UsbBridgeDone d;
    zero(&d, sizeof(d));
    d.tag = s.tag;
    d.status = s.status;
    d.actual = s.actual;
    d.npkt = isoc ? s.npkt : 0;
    uint32_t n = 0;
    if (isoc) {
        for (uint32_t i = 0; i < s.npkt; i++) {
            d.pkt[i].actual = s.pkt_actual[i];
            d.pkt[i].status = s.pkt_status[i];
            if (s.kind == UB_ISOCH_IN && s.status == 0 && s.pkt_status[i] == 0)
                n += s.pkt_actual[i];
        }
        if (s.status == 0 && s.kind == UB_ISOCH_IN && n > USB_BRIDGE_DATA)
            n = USB_BRIDGE_DATA;
    } else {
        n = (in && s.status == 0) ? s.actual : 0;
        if (n > s.len) n = s.len;
    }
    if (cap < sizeof(d) + n) {
        SpinLockGuard g(g_lock);
        if (s.state == S_REAPING) s.state = S_DONE;
        return -22;
    }
    if (UAccess::CopyToUser(out_va, &d, sizeof(d))) {
        SpinLockGuard g(g_lock);
        if (s.state == S_REAPING) s.state = S_DONE;
        return -14;
    }
    if (n) {
        if (isoc) {
            if (s.kind == UB_ISOCH_IN) {
                uint64_t off = 0, dst = out_va + sizeof(d);
                for (uint32_t i = 0; i < s.npkt && off + s.pkt_actual[i] <= n; i++) {
                    uint32_t a = s.pkt_actual[i];
                    if (s.status != 0 || s.pkt_status[i] != 0) continue;
                    if (a && UAccess::CopyToUser(dst + off, s.buf + s.pkt_off[i], a)) {
                        SpinLockGuard g(g_lock);
                        if (s.state == S_REAPING) s.state = S_DONE;
                        return -14;
                    }
                    off += a;
                }
            }
        } else if (UAccess::CopyToUser(out_va + sizeof(d), s.buf, n)) {
            SpinLockGuard g(g_lock);
            if (s.state == S_REAPING) s.state = S_DONE;
            return -14;
        }
    }
    SpinLockGuard g(g_lock);
    if (s.state == S_REAPING) __atomic_store_n(&s.state, (uint8_t)S_FREE, __ATOMIC_RELEASE);
    return 1;
}

int64_t UsbBridge::Cancel(uint64_t as, uint64_t ep) {
    SpinLockGuard g(g_lock);
    State* st = by_as(as);
    if (!st) return -1;
    int e = ep_by_addr(*st, (uint8_t)ep);
    for (int i = 0; i < USB_BRIDGE_SLOTS; i++) {
        Slot& sl = st->slot[i];
        if (sl.state == S_QUEUED && sl.ep == (uint8_t)ep && sl.kind != UB_CONTROL)
            done(sl, -104, 0);
    }
    if (e >= 0) st->ep[e].cancel = true;
    return 0;
}

void UsbBridge::Release(uint64_t as) {
    SpinLockGuard g(g_lock);
    State* st = by_as(as);
    if (!st) return;
    // rings stay (the controller may still hold trbs); Service stops the
    // endpoints and frees the slots.
    st->as = 0;
    st->releasing = true;
    st->rel_tries = 0;
    st->rel_next_ms = 0;
    for (int i = 0; i < USB_BRIDGE_EPS; i++)
        if (st->ep[i].used) st->ep[i].cancel = true;
    for (int i = 0; i < USB_BRIDGE_SLOTS; i++)
        if (st->slot[i].state == S_QUEUED) done(st->slot[i], -104, 0);
}

void UsbBridge::RunSetAlt(int s, int b) {
    State& st = g_st[b];
    Slot& sl = st.slot[s];
    uint8_t rt = sl.setup[0], req = sl.setup[1];
    uint16_t val = (uint16_t)(sl.setup[2] | (sl.setup[3] << 8));
    uint16_t idx = (uint16_t)(sl.setup[4] | (sl.setup[5] << 8));
    bool ok = USB::GidControl(st.gid, rt, req, val, idx, 0, nullptr);
    if (!ok) { done(sl, -32, 0); return; }
    static uint8_t cfg[1024];
    int total = 0;
    if (!USB::GidGetConfig(st.gid, 0, cfg, (int)sizeof(cfg), &total)) { done(sl, 0, 0); return; }
    XhciState* saved = USB::S;
    USB::UseController(USB::GidCtl(st.gid));
    int didx = USB::GidIdx(st.gid);
    USBDeviceRuntime& rtdev = USB::S->x_runtime[didx];
    uint32_t stride = USB::S->x_ctx_stride;
    uint32_t* icc = USB::InputControlCtx(didx);
    icc[0] = 0;
    icc[1] = 1u;
    struct Pick { uint8_t addr, attr, interval, mult, burst; uint16_t mps; bool changed; };
    Pick pick[USB_BRIDGE_EPS];
    zero(pick, sizeof(pick));
    int naddr = 0;
    uint8_t cur_intf = 0xFF, cur_alt = 0xFF;
    for (int p = 0; p + 2 <= total; ) {
        uint8_t len = cfg[p], type = cfg[p + 1];
        if (!len) break;
        if (type == 4 && p + 9 <= total) {
            cur_intf = cfg[p + 2];
            cur_alt = cfg[p + 3];
            p += len;
            continue;
        }
        if (type == 5 && p + 7 <= total) {
            bool use = (cur_intf == (uint8_t)idx) ? (cur_alt == (uint8_t)val) : (cur_alt == 0);
            if (use && naddr < USB_BRIDGE_EPS) {
                uint8_t addr = cfg[p + 2], attr = cfg[p + 3] & 3;
                uint16_t raw = (uint16_t)(cfg[p + 4] | (cfg[p + 5] << 8));
                if (attr >= 1 && attr <= 3) {
                    Pick& q = pick[naddr++];
                    q.addr = addr;
                    q.attr = attr;
                    q.mps = raw & 0x7FF;
                    q.mult = (uint8_t)((raw >> 11) & 3);
                    q.interval = cfg[p + 6];
                    q.changed = (cur_intf == (uint8_t)idx);   // target interface endpoints are re-added
                    q.burst = (rtdev.speed == USB_SPEED_HIGH && (attr == 1 || attr == 3)) ? q.mult : 0;
                    if (rtdev.speed < USB_SPEED_HIGH) q.mult = 0;
                }
            }
            p += len;
            continue;
        }
        p += len;
    }
    bool keep[USB_BRIDGE_EPS];
    for (int i = 0; i < USB_BRIDGE_EPS; i++) keep[i] = false;
    uint32_t max_dci = 1;
    for (int i = 0; i < naddr; i++) {
        Pick& q = pick[i];
        uint8_t dci = (uint8_t)(((q.addr & 0x0F) * 2) + ((q.addr & 0x80) ? 1 : 0));
        int ei = ep_by_dci(st, dci);
        Ep* ep = (ei >= 0 && st.ep[ei].addr == q.addr) ? &st.ep[ei] : nullptr;
        if (ep && !q.changed) {
            // an endpoint of another interface that stays as it is: do not add it
            // to the configure command and do not touch its context
            keep[ei] = true;
            if (dci > max_dci) max_dci = dci;
            continue;
        }
        if (ep) {
            // target interface endpoint already enabled: stop it and drop+re-add
            // it with a fresh ring so the controller does not see an add without drop
            keep[ei] = true;
            if (!st.gone && USB::GidValid(st.gid)) {
                xHCI_TRB c = {};
                c.control = TRB_TYPE(TRB_STOP_EP) | ((uint32_t)rtdev.slot << 24) | ((uint32_t)ep->dci << 16);
                xHCI_TRB r = {};
                USB::SubmitCommandTimeout(&c, &r, TEARDOWN_CMD_MS);
                xHCI_TRB d = {};
                d.parameter = KernelPhysOf(&ep->ring[ep->idx]) | (ep->cycle ? 1u : 0u);
                d.control = TRB_TYPE(TRB_SET_TR_DEQ) | ((uint32_t)rtdev.slot << 24) | ((uint32_t)ep->dci << 16);
                USB::SubmitCommandTimeout(&d, &r, TEARDOWN_CMD_MS);
            }
            icc[0] |= 1u << dci;
            if (ep->ring) zero(ep->ring, 4096);
            ep->idx = 0;
            ep->cycle = true;
            ep->cancel = false;
            ep->stopped = false;
            ep->recover = false;
            ep->type = q.attr;
            ep->mps = q.mps;
            ep->ring[RING_N - 1].parameter = KernelPhysOf(ep->ring);
            ep->ring[RING_N - 1].control = TRB_TYPE(TRB_LINK) | TRB_ENT;
            SpinLockGuard g(g_lock);
            for (int k = 0; k < USB_BRIDGE_SLOTS; k++) {
                Slot& q2 = st.slot[k];
                if ((q2.state == S_INFLIGHT || q2.state == S_QUEUED) && q2.ep == ep->addr)
                    done(q2, -104, 0);
            }
        } else {
            for (int e = 0; e < USB_BRIDGE_EPS; e++)
                if (!st.ep[e].used) { ep = &st.ep[e]; keep[e] = true; break; }
            if (!ep) { done(sl, -12, 0); USB::S = saved; return; }
            zero(ep, sizeof(*ep));
            ep->ring = (xHCI_TRB*)PMM::AllocBytes(4096);
            if (!ep->ring) { done(sl, -12, 0); USB::S = saved; return; }
            zero(ep->ring, 4096);
            ep->used = true;
            ep->addr = q.addr;
            ep->type = q.attr;
            ep->mps = q.mps;
            ep->dci = dci;
            ep->idx = 0;
            ep->cycle = true;
            ep->ring[RING_N - 1].parameter = KernelPhysOf(ep->ring);
            ep->ring[RING_N - 1].control = TRB_TYPE(TRB_LINK) | TRB_ENT;
        }
        uint32_t eptype = q.attr == 2 ? ((q.addr & 0x80) ? 6 : 2) :
                          q.attr == 1 ? ((q.addr & 0x80) ? 5 : 1) :
                                        ((q.addr & 0x80) ? 7 : 3);
        uint32_t xint = 0;
        if (q.attr == 1) {
            uint32_t bi = q.interval ? q.interval : 1;
            if (bi > 16) bi = 16;
            xint = bi - 1;
            if (rtdev.speed == USB_SPEED_FULL) xint += 3;
            if (xint > 15) xint = 15;
        } else if (q.attr == 3) {
            if (rtdev.speed == USB_SPEED_HIGH || rtdev.speed == USB_SPEED_SUPER)
                xint = q.interval ? q.interval - 1 : 0;
            else {
                uint32_t uf = (uint32_t)(q.interval ? q.interval : 1) * 8;
                xint = 0;
                while ((2u << xint) <= uf) xint++;
                if (xint < 3) xint = 3;
                if (xint > 10) xint = 10;
            }
        }
        uint32_t* c = USB::EndpointCtx(didx, dci);
        zero(c, stride);
        c[0] = (xint << 16) | ((uint32_t)q.mult << 8);
        c[1] = (q.attr == 1 ? 0u : 3u << 1) | (eptype << 3) |
               ((uint32_t)q.burst << 8) | ((uint32_t)q.mps << 16);
        uint64_t deq = KernelPhysOf(ep->ring) | 1;
        c[2] = (uint32_t)deq;
        c[3] = (uint32_t)(deq >> 32);
        uint32_t esit = (uint32_t)q.mps * (q.attr == 1 ? (q.mult + 1u) : (q.burst + 1u));
        if (esit > 0xFFFF) esit = 0xFFFF;
        c[4] = (q.attr == 1 || q.attr == 3) ? ((esit << 16) | esit) : 0;
        icc[1] |= 1u << dci;
        if (dci > max_dci) max_dci = dci;
    }
    for (int e = 0; e < USB_BRIDGE_EPS; e++) {
        Ep& ep = st.ep[e];
        if (!ep.used || keep[e]) continue;
        if (!st.gone && USB::GidValid(st.gid)) {
            xHCI_TRB c = {};
            c.control = TRB_TYPE(TRB_STOP_EP) | ((uint32_t)rtdev.slot << 24) | ((uint32_t)ep.dci << 16);
            xHCI_TRB r = {};
            USB::SubmitCommandTimeout(&c, &r, TEARDOWN_CMD_MS);
            xHCI_TRB d = {};
            d.parameter = KernelPhysOf(&ep.ring[ep.idx]) | (ep.cycle ? 1u : 0u);
            d.control = TRB_TYPE(TRB_SET_TR_DEQ) | ((uint32_t)rtdev.slot << 24) | ((uint32_t)ep.dci << 16);
            USB::SubmitCommandTimeout(&d, &r, TEARDOWN_CMD_MS);
        }
        icc[0] |= 1u << ep.dci;
        ep.used = false;
        ep.cancel = false;
        SpinLockGuard g(g_lock);
        for (int k = 0; k < USB_BRIDGE_SLOTS; k++) {
            Slot& q = st.slot[k];
            if ((q.state == S_INFLIGHT || q.state == S_QUEUED) && q.ep == ep.addr)
                done(q, -104, 0);
        }
    }
    uint32_t* sc = USB::SlotCtx(didx);
    sc[0] = (sc[0] & ~((uint32_t)0x1Fu << 27)) | ((max_dci & 0x1F) << 27);
    xHCI_TRB cmd = {};
    cmd.parameter = KernelPhysOf(rtdev.input_ctx);
    cmd.control = TRB_TYPE(TRB_CONFIG_EP) | ((uint32_t)rtdev.slot << 24);
    xHCI_TRB res = {};
    bool cok = USB::SubmitCommand(&cmd, &res) && ((res.status >> 24) & 0xFF) == TRB_CC_SUCCESS;
    USB::S = saved;
    SerialLogger::Log("[usbbr] alt ");
    SerialLogger::LogDec((int)val);
    SerialLogger::Log(" intf ");
    SerialLogger::LogDec((int)idx);
    SerialLogger::Log(", ");
    SerialLogger::LogDec(naddr);
    SerialLogger::Log(cok ? " endpoints ready\r\n" : " endpoints: configure FAILED\r\n");
    done(sl, cok ? 0 : -5, 0);
}

// stop one endpoint and set its dequeue to the producer position; the
// caller is in Service context, never the event handler.
bool UsbBridge::StopEp(int b, int e) {
    State& st = g_st[b];
    Ep& ep = st.ep[e];
    if (!ep.used || ep.stopped) return true;
    if (g_bt_no_stop) return true;   // test-only: skip Stop Endpoint and Drop
    if (st.gone || !USB::GidValid(st.gid)) {
        ep.stopped = true;
        return true;
    }
    XhciState* saved = USB::S;
    USB::UseController(USB::GidCtl(st.gid));
    int idx = USB::GidIdx(st.gid);
    USBDeviceRuntime& rt = USB::S->x_runtime[idx];
    xHCI_TRB c = {};
    c.control = TRB_TYPE(TRB_STOP_EP) | ((uint32_t)rt.slot << 24) | ((uint32_t)ep.dci << 16);
    xHCI_TRB r = {};
    if (!USB::SubmitCommandTimeout(&c, &r, TEARDOWN_CMD_MS)) { USB::S = saved; return false; }
    uint8_t cc = (uint8_t)((r.status >> 24) & 0xFF);
    if (cc != TRB_CC_SUCCESS && cc != 19) { USB::S = saved; return false; }
    if (cc == 19) {
        c.control = TRB_TYPE(TRB_RESET_EP) | ((uint32_t)rt.slot << 24) | ((uint32_t)ep.dci << 16);
        r = {};
        if (!USB::SubmitCommandTimeout(&c, &r, TEARDOWN_CMD_MS) ||
            ((r.status >> 24) & 0xFF) != TRB_CC_SUCCESS) { USB::S = saved; return false; }
    }
    xHCI_TRB d = {};
    d.parameter = KernelPhysOf(&ep.ring[ep.idx]) | (ep.cycle ? 1u : 0u);
    d.control = TRB_TYPE(TRB_SET_TR_DEQ) | ((uint32_t)rt.slot << 24) | ((uint32_t)ep.dci << 16);
    xHCI_TRB r2 = {};
    bool got2 = USB::SubmitCommandTimeout(&d, &r2, TEARDOWN_CMD_MS) &&
                ((r2.status >> 24) & 0xFF) == TRB_CC_SUCCESS;
    USB::S = saved;
    if (!got2) return false;
    ep.stopped = true;
    if (g_bt_hold) g_bt_eps_stopped++;
    return true;
}

// drop stopped endpoint contexts with Configure Endpoint before the rings are
// freed or the same dci is added again.
bool UsbBridge::DropEndpoints(int b, uint32_t bits) {
    State& st = g_st[b];
    if (!bits || st.gone || !USB::GidValid(st.gid)) return true;
    if (g_bt_no_stop) return true;   // paired with the StopEp test bypass
    XhciState* saved = USB::S;
    USB::UseController(USB::GidCtl(st.gid));
    int idx = USB::GidIdx(st.gid);
    USBDeviceRuntime& rt = USB::S->x_runtime[idx];
    uint32_t* icc = USB::InputControlCtx(idx);
    zero(icc, 64);
    icc[0] = bits;   // drop context flags
    // linux always adds the slot context back with Configure Endpoint and
    // lowers Context Entries to the highest kept dci (ep0 only here).
    icc[1] = 1u;
    uint32_t* sc = USB::SlotCtx(idx);
    sc[0] = (sc[0] & ~((uint32_t)0x1F << 27)) | (1u << 27);
    xHCI_TRB cmd = {};
    cmd.parameter = KernelPhysOf(rt.input_ctx);
    cmd.control = TRB_TYPE(TRB_CONFIG_EP) | ((uint32_t)rt.slot << 24);
    xHCI_TRB res = {};
    bool ok = USB::SubmitCommandTimeout(&cmd, &res, TEARDOWN_CMD_MS) &&
              ((res.status >> 24) & 0xFF) == TRB_CC_SUCCESS;
    USB::S = saved;
    return ok;
}

// Release: stop every endpoint, wait for each command in Service context,
// drop the contexts, and only then free slots, buffers and rings.
void UsbBridge::FinishRelease(int b) {
    State& st = g_st[b];
    if (!st.used || !st.releasing || st.as) return;
    uint64_t now = Timer::GetRealMs64();
    if (now < st.rel_next_ms) return;
    if (st.rel_tries >= RELEASE_TRIES) {
        bool reset_ok = true;
        if (!st.gone && USB::GidValid(st.gid)) {
            XhciState* saved = USB::S;
            USB::UseController(USB::GidCtl(st.gid));
            int idx = USB::GidIdx(st.gid);
            USBDeviceRuntime& rt = USB::S->x_runtime[idx];
            xHCI_TRB cmd = {};
            cmd.control = TRB_TYPE(TRB_RESET_DEV) | ((uint32_t)rt.slot << 24);
            xHCI_TRB res = {};
            reset_ok = USB::SubmitCommandTimeout(&cmd, &res, TEARDOWN_CMD_MS) &&
                       ((res.status >> 24) & 0xFF) == TRB_CC_SUCCESS;
            USB::S = saved;
        }
        if (!reset_ok) {
            int slots = 0, eps = 0;
            for (int i = 0; i < USB_BRIDGE_SLOTS; i++) if (st.slot[i].buf) slots++;
            for (int i = 0; i < USB_BRIDGE_EPS; i++) if (st.ep[i].ring) eps++;
            SerialLogger::Log("[usbbr] release reset failed, leaking slots=");
            SerialLogger::LogDec(slots);
            SerialLogger::Log(" eps="); SerialLogger::LogDec(eps);
            SerialLogger::Log("\r\n");
        }
        SpinLockGuard g(g_lock);
        if (reset_ok) free_state_mem(st);   // reset proves the controller stopped
        // reset failure: buffers and rings are deliberately not reused
        zero(&st, sizeof(st));
        if (g_bt_hold) __atomic_store_n(&g_bt_ready, true, __ATOMIC_RELEASE);
        return;
    }
    bool ok = true;
    for (int i = 0; i < USB_BRIDGE_EPS; i++)
        if (st.ep[i].used && !StopEp(b, i)) { ok = false; break; }
    uint32_t bits = 0;
    for (int i = 0; i < USB_BRIDGE_EPS; i++)
        if (st.ep[i].used) bits |= 1u << st.ep[i].dci;
    if (ok && !DropEndpoints(b, bits)) ok = false;
    if (!ok) {
        st.rel_tries++;
        uint64_t delay = st.rel_tries == 1 ? 100 : (st.rel_tries == 2 ? 300 : 0);
        st.rel_next_ms = Timer::GetRealMs64() + delay;
        if (g_trace) {
            SerialLogger::Log("[usbbr] release retry=");
            SerialLogger::LogDec(st.rel_tries);
            SerialLogger::Log(" delay_ms=");
            SerialLogger::LogDec((int)delay);
            SerialLogger::Log("\r\n");
        }
        return;
    }
    SpinLockGuard g(g_lock);
    if (g_trace) {
        int slots = 0, eps = 0;
        for (int i = 0; i < USB_BRIDGE_SLOTS; i++) if (st.slot[i].buf) slots++;
        for (int i = 0; i < USB_BRIDGE_EPS; i++) if (st.ep[i].ring) eps++;
        SerialLogger::Log("[usbbr] release slots="); SerialLogger::LogDec(slots);
        SerialLogger::Log(" eps="); SerialLogger::LogDec(eps);
        SerialLogger::Log("\r\n");
    }
    free_state_mem(st);
    zero(&st, sizeof(st));
    if (g_bt_hold) __atomic_store_n(&g_bt_ready, true, __ATOMIC_RELEASE);
}

void UsbBridge::RunControl(int s, int b) {
    State& st = g_st[b];
    Slot& sl = st.slot[s];
    uint8_t rt = sl.setup[0], req = sl.setup[1];
    uint16_t val = (uint16_t)(sl.setup[2] | (sl.setup[3] << 8));
    uint16_t idx = (uint16_t)(sl.setup[4] | (sl.setup[5] << 8));
    uint16_t len = (uint16_t)(sl.setup[6] | (sl.setup[7] << 8));
    if (len > USB_BRIDGE_DATA || len > sl.len) { done(sl, -22, 0); return; }
    if (!USB::GidValid(st.gid)) { done(sl, -19, 0); return; }
    XhciState* saved = USB::S;
    USB::UseController(USB::GidCtl(st.gid));
    int idx_ = USB::GidIdx(st.gid);
    uint64_t trbs[3] = {};
    int nt = 0;
    bool ok = USB::ControlEnqueue(idx_, rt, req, val, idx, len,
                                  len ? sl.buf : nullptr, trbs, &nt);
    USB::S = saved;
    if (!ok) { done(sl, -32, 0); return; }
    SpinLockGuard g(g_lock);
    if (sl.state != S_FILLING) return;
    sl.len = len;
    sl.trb_count = (uint8_t)(nt > 3 ? 3 : nt);
    for (int i = 0; i < sl.trb_count; i++) sl.trb_phys[i] = trbs[i];
    sl.sent_ms = Timer::GetRealMs64();
    sl.attempts++;
    __atomic_store_n(&sl.state, (uint8_t)S_INFLIGHT, __ATOMIC_RELEASE);
}

// set_configuration plus the xhci endpoint contexts of every alternate setting
// 0 endpoint. sco (isochronous) alternates get their own set alt path.
void UsbBridge::RunConfig(int s, int b) {
    State& st = g_st[b];
    Slot& sl = st.slot[s];
    uint8_t value = sl.setup[2];
    static uint8_t cfg[1024];
    int total = 0;
    bool had_ep = false;
    for (int i = 0; i < USB_BRIDGE_EPS; i++)
        if (st.ep[i].used) had_ep = true;
    if (had_ep) {
        {
            SpinLockGuard g(g_lock);
            st.configuring = true;
        }
        bool stopped = true;
        for (int i = 0; i < USB_BRIDGE_EPS && stopped; i++)
            if (st.ep[i].used && !StopEp(b, i)) stopped = false;
        uint32_t bits = 0;
        for (int i = 0; i < USB_BRIDGE_EPS; i++)
            if (st.ep[i].used) bits |= 1u << st.ep[i].dci;
        if (!stopped || !DropEndpoints(b, bits)) {
            SpinLockGuard g(g_lock);
            st.configuring = false;
            done(sl, -5, 0);
            return;
        }
        {
            SpinLockGuard g(g_lock);
            for (int i = 0; i < USB_BRIDGE_SLOTS; i++) {
                Slot& q = st.slot[i];
                if ((q.state == S_INFLIGHT || q.state == S_QUEUED) && q.ep &&
                    ep_by_addr(st, q.ep) >= 0)
                    done(q, -104, 0);
            }
            for (int i = 0; i < USB_BRIDGE_EPS; i++) {
                Ep& ep = st.ep[i];
                if (ep.ring) PMM::FreeBytes(ep.ring, 4096);
                ep = Ep{};
            }
        }
    }
    if (!USB::GidGetConfig(st.gid, 0, cfg, (int)sizeof(cfg), &total)) {
        if (had_ep) { SpinLockGuard g(g_lock); st.configuring = false; }
        done(sl, -5, 0);
        return;
    }
    if (!USB::GidSetConfig(st.gid, value)) {
        if (had_ep) { SpinLockGuard g(g_lock); st.configuring = false; }
        done(sl, -5, 0);
        return;
    }
    XhciState* saved = USB::S;
    USB::UseController(USB::GidCtl(st.gid));
    int idx = USB::GidIdx(st.gid);
    USBDeviceRuntime& rt = USB::S->x_runtime[idx];
    uint32_t stride = USB::S->x_ctx_stride;
    uint32_t* icc = USB::InputControlCtx(idx);
    zero(icc, 64);
    icc[0] = 0;
    icc[1] = 1u;
    uint8_t max_dci = 1;
    int n = 0;
    uint32_t seen_dci = 1u;   // dci 0/1 are ep0, never a configured endpoint
    uint8_t cur_alt = 0xFF;
    for (int p = 0; p + 2 <= total; ) {
        uint8_t len = cfg[p], type = cfg[p + 1];
        if (!len) break;
        if (type == 4 && p + 9 <= total) cur_alt = cfg[p + 3];
        if (type == 5 && cur_alt == 0 && p + 7 <= total && n < USB_BRIDGE_EPS) {
            uint8_t addr = cfg[p + 2], attr = cfg[p + 3] & 3, interval = cfg[p + 6];
            uint16_t raw = (uint16_t)(cfg[p + 4] | (cfg[p + 5] << 8));
            uint16_t mps = raw & 0x7FF;
            uint8_t dci = (uint8_t)(((addr & 0x0F) * 2) + ((addr & 0x80) ? 1 : 0));
            if ((attr == 2 || attr == 3) && (addr & 0x0F) && mps &&
                dci > 1 && !(seen_dci & (1u << dci))) {
                seen_dci |= 1u << dci;
                Ep& ep = st.ep[n];
                if (!ep.ring) ep.ring = (xHCI_TRB*)PMM::AllocBytes(4096);
                if (!ep.ring) {
                    if (had_ep) { SpinLockGuard g(g_lock); st.configuring = false; }
                    done(sl, -12, 0); USB::S = saved; return;
                }
                zero(ep.ring, 4096);
                ep.used = true;
                ep.addr = addr;
                ep.type = attr;
                ep.mps = mps;
                ep.idx = 0;
                ep.cycle = true;
                ep.cancel = false;
                ep.stopped = false;
                ep.recover = false;
                ep.dci = dci;
                ep.ring[RING_N - 1].parameter = KernelPhysOf(ep.ring);
                ep.ring[RING_N - 1].control = TRB_TYPE(TRB_LINK) | TRB_ENT;
                uint32_t eptype = attr == 2 ? ((addr & 0x80) ? 6 : 2) : ((addr & 0x80) ? 7 : 3);
                uint32_t xint = 0;
                if (attr == 3) {
                    if (rt.speed == USB_SPEED_HIGH || rt.speed == USB_SPEED_SUPER)
                        xint = interval ? interval - 1 : 0;
                    else {
                        uint32_t uf = (uint32_t)(interval ? interval : 1) * 8;
                        xint = 0;
                        while ((2u << xint) <= uf) xint++;
                        if (xint < 3) xint = 3;
                        if (xint > 10) xint = 10;
                    }
                }
                uint32_t* c = USB::EndpointCtx(idx, ep.dci);
                zero(c, stride);
                c[0] = xint << 16;
                c[1] = (3u << 1) | (eptype << 3) | ((uint32_t)mps << 16);
                uint64_t deq = KernelPhysOf(ep.ring) | 1;
                c[2] = (uint32_t)deq;
                c[3] = (uint32_t)(deq >> 32);
                c[4] = attr == 3 ? (((uint32_t)mps * ((raw >> 11) & 3) + mps) & 0xFFFF) |
                                     ((((uint32_t)mps * ((raw >> 11) & 3) + mps) & 0xFFFF) << 16) : 0;
                icc[1] |= 1u << ep.dci;
                if (ep.dci > max_dci) max_dci = ep.dci;
                n++;
            }
        }
        p += len;
    }
    for (int i = n; i < USB_BRIDGE_EPS; i++) st.ep[i].used = false;
    bool ok = true;
    if (n) {
        uint32_t* sc = USB::SlotCtx(idx);
        sc[0] = (sc[0] & ~(0x1Fu << 27)) | ((uint32_t)max_dci << 27);
        xHCI_TRB cmd = {};
        cmd.parameter = KernelPhysOf(rt.input_ctx);
        cmd.control = TRB_TYPE(TRB_CONFIG_EP) | ((uint32_t)rt.slot << 24);
        xHCI_TRB res = {};
        ok = USB::SubmitCommand(&cmd, &res) && ((res.status >> 24) & 0xFF) == TRB_CC_SUCCESS;
    }
    USB::S = saved;
    SerialLogger::Log("[usbbr] config ");
    SerialLogger::LogDec(value);
    SerialLogger::Log(", ");
    SerialLogger::LogDec(n);
    if (had_ep) { SpinLockGuard g(g_lock); st.configuring = false; }
    SerialLogger::Log(ok ? " endpoints ready\r\n" : " endpoints: configure FAILED\r\n");
    done(sl, ok ? 0 : -5, 0);
}

// put one transfer on its endpoint ring and ring the doorbell.
void UsbBridge::Queue(int s, int b) {
    State& st = g_st[b];
    Slot& sl = st.slot[s];
    int e = ep_by_addr(st, sl.ep);
    if (e < 0) { done(sl, -2, 0); return; }
    Ep& ep = st.ep[e];
    XhciState* saved = USB::S;
    USB::UseController(USB::GidCtl(st.gid));
    int idx = USB::GidIdx(st.gid);
    if (ep.stopped) {
        // the stop already reset the endpoint; point its dequeue at the next trb
        xHCI_TRB d = {};
        d.parameter = KernelPhysOf(&ep.ring[ep.idx]) | (ep.cycle ? 1u : 0u);
        d.control = TRB_TYPE(TRB_SET_TR_DEQ) |
                    ((uint32_t)USB::S->x_runtime[idx].slot << 24) | ((uint32_t)ep.dci << 16);
        xHCI_TRB r = {};
        if (!USB::SubmitCommandTimeout(&d, &r, TEARDOWN_CMD_MS) ||
            ((r.status >> 24) & 0xFF) != TRB_CC_SUCCESS) {
            USB::S = saved;
            done(sl, -71, 0);
            return;
        }
        ep.stopped = false;
    }
    xHCI_TRB* t = &ep.ring[ep.idx];
    uint64_t trb = KernelPhysOf(t);
    t->parameter = KernelPhysOf(sl.buf);
    t->status = sl.len;
    __asm__ __volatile__("" ::: "memory");
    t->control = TRB_TYPE(TRB_NORMAL) | TRB_IOC | (sl.kind == UB_BULK_IN || sl.kind == UB_INTR_IN ? TRB_ISP : 0) |
                 (ep.cycle ? TRB_CYCLE : 0);
    if (++ep.idx >= RING_N - 1) {
        ep.ring[RING_N - 1].parameter = KernelPhysOf(ep.ring);
        ep.ring[RING_N - 1].control = TRB_TYPE(TRB_LINK) | TRB_ENT | (ep.cycle ? TRB_CYCLE : 0);
        ep.idx = 0;
        ep.cycle = !ep.cycle;
    }
    {
        SpinLockGuard g(g_lock);
        if (sl.state != S_FILLING) { USB::S = saved; return; }
        sl.trb_count = 1;
        sl.trb_phys[0] = trb;
        __atomic_store_n(&sl.state, (uint8_t)S_INFLIGHT, __ATOMIC_RELEASE);
    }
    USB::WriteDoorbell(USB::S->x_runtime[idx].slot, ep.dci);
    USB::S = saved;
}

// one isoc td per packet, all queued before the doorbell.
void UsbBridge::QueueIso(int s, int b) {
    State& st = g_st[b];
    Slot& sl = st.slot[s];
    int e = ep_by_addr(st, sl.ep);
    if (e < 0) { done(sl, -2, 0); return; }
    Ep& ep = st.ep[e];
    XhciState* saved = USB::S;
    USB::UseController(USB::GidCtl(st.gid));
    int idx = USB::GidIdx(st.gid);
    __atomic_store_n(&sl.state, (uint8_t)S_INFLIGHT, __ATOMIC_RELEASE);
    for (uint32_t k = 0; k < sl.npkt; k++) {
        xHCI_TRB* t = &ep.ring[ep.idx];
        sl.pkt_trb[k] = KernelPhysOf(t);
        t->parameter = KernelPhysOf(sl.buf) + sl.pkt_off[k];
        t->status = sl.pkt_len[k] & 0x1FFFFu;
        t->control = TRB_TYPE(TRB_ISOCH) | TRB_ISO_SIA | TRB_IOC |
                     (sl.kind == UB_ISOCH_IN ? TRB_ISP : 0) |
                     (ep.cycle ? TRB_CYCLE : 0);
        if (++ep.idx >= RING_N - 1) {
            ep.ring[RING_N - 1].parameter = KernelPhysOf(ep.ring);
            ep.ring[RING_N - 1].control = TRB_TYPE(TRB_LINK) | TRB_ENT | (ep.cycle ? TRB_CYCLE : 0);
            ep.idx = 0;
            ep.cycle = !ep.cycle;
        }
    }
    USB::WriteDoorbell(USB::S->x_runtime[idx].slot, ep.dci);
    USB::S = saved;
}

// stop a cancelled endpoint and drop what sat on it
void UsbBridge::RunCancel() {
    for (int b = 0; b < USB_BRIDGE_DEVS; b++) {
        State& st = g_st[b];
        if (!st.used || st.releasing) continue;
        for (int i = 0; i < USB_BRIDGE_EPS; i++) {
            Ep& ep = st.ep[i];
            if (!ep.used || !ep.cancel) continue;
            ep.cancel = false;
            if (g_dbg_cancel < 40) {
                g_dbg_cancel++;
                SerialLogger::Log("[usbbr] cancel ep=");
                SerialLogger::LogDec((int)ep.addr);
                SerialLogger::Log(" dci=");
                SerialLogger::LogDec((int)ep.dci);
                SerialLogger::Log("\r\n");
            }
            uint64_t now = Timer::GetRealMs64();
            if (ep.cancel_next_ms && now < ep.cancel_next_ms) { ep.cancel = true; continue; }
            bool stopped = true;
            if (!st.gone && USB::GidValid(st.gid)) stopped = StopEp(b, i);
            if (!stopped) {
                // the td is still on the ring: completing the slot now would let
                // the caller reuse a buffer the controller may still write
                if (ep.cancel_tries < 5) {
                    ep.cancel_tries++;
                    ep.cancel_next_ms = now + 100;
                    ep.cancel = true;
                    continue;
                }
                // five stops failed: reset the endpoint or the device so the
                // controller lets go of the td, then end the cancel
                if (!st.gone && USB::GidValid(st.gid)) {
                    XhciState* saved = USB::S;
                    USB::UseController(USB::GidCtl(st.gid));
                    int idx = USB::GidIdx(st.gid);
                    USBDeviceRuntime& rt = USB::S->x_runtime[idx];
                    xHCI_TRB c = {};
                    c.control = TRB_TYPE(TRB_RESET_EP) | ((uint32_t)rt.slot << 24) | ((uint32_t)ep.dci << 16);
                    xHCI_TRB r = {};
                    bool rok = USB::SubmitCommandTimeout(&c, &r, TEARDOWN_CMD_MS) &&
                               ((r.status >> 24) & 0xFF) == TRB_CC_SUCCESS;
                    if (!rok) {
                        xHCI_TRB d = {};
                        d.control = TRB_TYPE(TRB_RESET_DEV) | ((uint32_t)rt.slot << 24);
                        xHCI_TRB r2 = {};
                        rok = USB::SubmitCommandTimeout(&d, &r2, TEARDOWN_CMD_MS) &&
                              ((r2.status >> 24) & 0xFF) == TRB_CC_SUCCESS;
                    }
                    USB::S = saved;
                    if (!rok) {
                        SerialLogger::Log("[usbbr] cancel reset failed\r\n");
                    }
                }
            }
            ep.cancel_tries = 0;
            ep.cancel_next_ms = 0;
            SpinLockGuard g(g_lock);
            for (int k = 0; k < USB_BRIDGE_SLOTS; k++) {
                Slot& sl = st.slot[k];
                if ((sl.state == S_INFLIGHT || sl.state == S_QUEUED) && sl.ep == ep.addr)
                    done(sl, -104, 0);   // econnreset
            }
        }
    }
}

void UsbBridge::Service() {
    {
        SpinLockGuard g(g_lock);
        reap_deferred();
    }
    if (g_trace) {
        static uint64_t next_ms;
        uint64_t now = Timer::GetRealMs64();
        if (now >= next_ms) {
            next_ms = now + 2000;
            uint32_t states = 0, slots = 0, eps = 0;
            {
                SpinLockGuard g(g_lock);
                for (int b = 0; b < USB_BRIDGE_DEVS; b++) {
                    State& st = g_st[b];
                    if (!st.used) continue;
                    states++;
                    for (int i = 0; i < USB_BRIDGE_SLOTS; i++)
                        if (st.slot[i].buf) slots++;
                    for (int i = 0; i < USB_BRIDGE_EPS; i++)
                        if (st.ep[i].ring) eps++;
                }
            }
            SerialLogger::Log("[usbbr] census states="); SerialLogger::LogDec((int)states);
            SerialLogger::Log(" slots="); SerialLogger::LogDec((int)slots);
            SerialLogger::Log(" eps="); SerialLogger::LogDec((int)eps);
            SerialLogger::Log("\r\n");
        }
    }
    bool any = false;
    for (int b = 0; b < USB_BRIDGE_DEVS; b++)
        if (g_st[b].used) any = true;
    if (!any) return;
    if (__atomic_exchange_n(&g_service_busy, 1, __ATOMIC_ACQUIRE)) return;
    for (int b = 0; b < USB_BRIDGE_DEVS; b++) {
        State& st = g_st[b];
        if (st.used && st.releasing) FinishRelease(b);
    }
    RunCancel();
    for (int b = 0; b < USB_BRIDGE_DEVS; b++) {
        State& st = g_st[b];
        if (!st.used || st.releasing || st.gone || st.as == 0) continue;
        bool do_ctl = false;
        {
            SpinLockGuard g(g_lock);
            if (st.ctl_recover) { st.ctl_recover = false; do_ctl = true; }
        }
        if (do_ctl && !st.configuring && USB::GidValid(st.gid))
            USB::RecoverControl(st.gid);
        for (int e = 0; e < USB_BRIDGE_EPS; e++) {
            bool do_ep = false;
            {
                SpinLockGuard g(g_lock);
                if (st.ep[e].recover) { st.ep[e].recover = false; do_ep = true; }
            }
            if (!do_ep || !st.ep[e].used || st.configuring || !USB::GidValid(st.gid))
                continue;
            Ep& ep = st.ep[e];
            XhciState* saved = USB::S;
            USB::UseController(USB::GidCtl(st.gid));
            bool ok = USB::RecoverEp(USB::GidIdx(st.gid), ep.dci, ep.ring, ep.idx, ep.cycle);
            USB::S = saved;
            if (!ok && !g_log_fail) {
                g_log_fail = true;
                SerialLogger::Log("[usbbr] endpoint recovery failed\r\n");
            }
        }
        // async control timeout: stop a running ep0, retry up to 3 tries
        for (int guard = 0; guard < USB_BRIDGE_SLOTS; guard++) {
            int ti = -1;
            bool fail = false;
            uint64_t now = Timer::GetRealMs64();
            {
                SpinLockGuard g(g_lock);
                for (int i = 0; i < USB_BRIDGE_SLOTS; i++) {
                    Slot& cs = st.slot[i];
                    if (cs.state != S_INFLIGHT || cs.kind != UB_CONTROL) continue;
                    if (now < cs.sent_ms || now - cs.sent_ms < 200) continue;
                    cs.state = S_FILLING;
                    fail = cs.attempts >= (uint32_t)CTL_RETRIES;
                    ti = i;
                    break;
                }
            }
            if (ti < 0) break;
            USB::StopControl(st.gid);
            {
                SpinLockGuard g(g_lock);
                Slot& cs = st.slot[ti];
                if (cs.kind == UB_CONTROL && cs.state == S_FILLING) {
                    if (fail) {
                        done(cs, CTL_TIMEOUT_ERR, 0);
                    } else {
                        cs.retry_at = Timer::GetRealMs64() + 50;
                        __atomic_store_n(&cs.state, (uint8_t)S_QUEUED, __ATOMIC_RELEASE);
                    }
                }
            }
        }
        for (int n = 0; n < USB_BRIDGE_SLOTS; n++) {
            int best = -1;
            uint64_t seq = ~0ull;
            {
                SpinLockGuard g(g_lock);
                bool ctl_busy = false;
                for (int i = 0; i < USB_BRIDGE_SLOTS; i++) {
                    Slot& cs = st.slot[i];
                    if (cs.state == S_INFLIGHT && cs.kind == UB_CONTROL) { ctl_busy = true; break; }
                }
                uint64_t now = Timer::GetRealMs64();
                for (int i = 0; i < USB_BRIDGE_SLOTS; i++) {
                    Slot& sl = st.slot[i];
                    uint8_t state = __atomic_load_n(&sl.state, __ATOMIC_ACQUIRE);
                    if (ctl_busy && (sl.kind == UB_CONTROL || sl.kind == UB_CONFIG ||
                                     sl.kind == UB_SET_ALT || sl.kind == UB_CLEAR_HALT))
                        continue;
                    if (state == S_QUEUED && sl.retry_at <= now && sl.seq < seq) {
                        seq = sl.seq;
                        best = i;
                    }
                }
                if (best >= 0)
                    __atomic_store_n(&st.slot[best].state, (uint8_t)S_FILLING, __ATOMIC_RELEASE);
            }
            if (best < 0) break;
            Slot& sl = st.slot[best];
            if (sl.kind == UB_CONTROL) {
                RunControl(best, b);
            } else if (sl.kind == UB_CONFIG) {
                RunConfig(best, b);
            } else if (sl.kind == UB_SET_ALT) {
                RunSetAlt(best, b);
            } else if (sl.kind == UB_CLEAR_HALT) {
                bool to = false;
                bool ok = USB::GidControlEx(st.gid, 0x02, 1, 0, sl.ep, 0, nullptr, 40, &to);
                if (to) {
                    SpinLockGuard g(g_lock);
                    if (sl.state == S_FILLING) {
                        if (++sl.attempts >= (uint32_t)CTL_RETRIES)
                            done(sl, CTL_TIMEOUT_ERR, 0);
                        else {
                            sl.retry_at = Timer::GetRealMs64() + 250;
                            __atomic_store_n(&sl.state, (uint8_t)S_QUEUED, __ATOMIC_RELEASE);
                        }
                    }
                    break;
                }
                done(sl, ok ? 0 : -32, 0);
            } else if (sl.kind == UB_ISOCH_IN || sl.kind == UB_ISOCH_OUT) {
                QueueIso(best, b);
            } else {
                Queue(best, b);
            }
        }
    }
    __atomic_store_n(&g_service_busy, 0, __ATOMIC_RELEASE);
}

bool UsbBridge::OnTransferEvent(int ctl, uint8_t slot, uint8_t dci, const xHCI_TRB& ev) {
    uint8_t cc = (uint8_t)((ev.status >> 24) & 0xFF);
    uint32_t residual = ev.status & 0x00FFFFFF;
    bool stopped_cc = is_stopped_cc(cc);
    for (int b = 0; b < USB_BRIDGE_DEVS; b++) {
        State& st = g_st[b];
        if (!st.used || st.as == 0 || st.gone || st.configuring || st.releasing) continue;
        if (USB::GidCtl(st.gid) != ctl || !USB::GidValid(st.gid)) continue;
        const USBDeviceRuntime* r = USB::GidRuntime(st.gid);
        if (!r || r->slot != slot) continue;
        if (dci == 1) {
            bool matched = false;
            {
                SpinLockGuard g(g_lock);
                for (int i = 0; i < USB_BRIDGE_SLOTS; i++) {
                    Slot& sl = st.slot[i];
                    if (sl.kind != UB_CONTROL || sl.state != S_INFLIGHT) continue;
                    if (!trb_matches(sl, ev.parameter)) continue;
                    matched = true;
                    if (stopped_cc) break;   // stopped is not an error
                    if (cc == TRB_CC_SUCCESS || cc == TRB_CC_SHORT_PKT) {
                        uint32_t actual = sl.len;
                        if ((sl.setup[0] & 0x80) && sl.setup[1] == 6 && sl.len >= 2) {
                            uint8_t ty = (uint8_t)sl.setup[3];
                            if (ty == 2 && sl.len >= 4) {
                                uint32_t total = sl.buf[2] | (sl.buf[3] << 8);
                                if (total && total < actual) actual = total;
                            } else if (sl.buf[0] && sl.buf[0] < actual) {
                                actual = sl.buf[0];
                            }
                        }
                        done(sl, 0, actual);
                    } else {
                        done(sl, cc == 6 ? -32 : -71, 0);
                        st.ctl_recover = true;   // Service runs RecoverControl
                    }
                    break;
                }
            }
            return matched || stopped_cc;
        }
        int e = ep_by_dci(st, dci);
        if (e < 0) return stopped_cc;
        Ep& ep = st.ep[e];
        bool matched = false, recover = false;
        {
            SpinLockGuard g(g_lock);
            for (int i = 0; i < USB_BRIDGE_SLOTS && !matched; i++) {
                Slot& sl = st.slot[i];
                if (sl.state != S_INFLIGHT) continue;
                if (sl.kind == UB_ISOCH_IN || sl.kind == UB_ISOCH_OUT) {
                    for (uint32_t k = 0; k < sl.npkt; k++) {
                        if (sl.pkt_trb[k] != ev.parameter || sl.pkt_done[k]) continue;
                        matched = true;
                        if (stopped_cc) break;
                        uint32_t l = sl.pkt_len[k];
                        uint32_t got = residual <= l ? l - residual : 0;
                        bool ok = (cc == TRB_CC_SUCCESS || cc == TRB_CC_SHORT_PKT);
                        sl.pkt_actual[k] = ok ? got : 0;
                        sl.pkt_status[k] = ok ? 0 : (cc == 6 ? -32 : -71);
                        sl.pkt_done[k] = 1;
                        sl.pkts_done++;
                        if (sl.pkts_done >= sl.npkt) {
                            uint32_t sum = 0;
                            for (uint32_t j = 0; j < sl.npkt; j++) sum += sl.pkt_actual[j];
                            done(sl, 0, sum);
                        }
                        break;
                    }
                    continue;
                }
                if (!trb_matches(sl, ev.parameter)) continue;
                matched = true;
                if (stopped_cc) {
                    if (g_dbg_stalecc < 8) {
                        g_dbg_stalecc++;
                        SerialLogger::Log("[usbbr] stopped ev hit live slot dci=");
                        SerialLogger::LogDec(dci);
                        SerialLogger::Log("\r\n");
                    }
                    break;
                }
                uint32_t got = residual <= sl.len ? sl.len - residual : 0;
                if (cc == TRB_CC_SUCCESS || cc == TRB_CC_SHORT_PKT) {
                    done(sl, 0, got);
                } else {
                    done(sl, cc == 6 ? -32 : -71, 0);
                    recover = true;
                }
            }
            if (recover) ep.recover = true;
        }
        if (matched || stopped_cc) return true;
        if (g_dbg_unmatched < 8) {
            g_dbg_unmatched++;
            SerialLogger::Log("[usbbr] unmatched ev slot=");
            SerialLogger::LogDec(slot);
            SerialLogger::Log(" dci=");
            SerialLogger::LogDec(dci);
            SerialLogger::Log(" cc=");
            SerialLogger::LogDec(cc);
            SerialLogger::Log(" param=");
            SerialLogger::LogDec((int)(ev.parameter & 0xffffffffu));
            SerialLogger::Log("\r\n");
        }
        return false;
    }
    return false;
}

bool UsbBridge::TestArm(uint64_t as, uint8_t pattern) {
    if (g_bt_hold) return false;
    SpinLockGuard g(g_lock);
    State* st = by_as(as);
    if (!st || st->gone || st->releasing) return false;
    uint32_t total = 0, nrec = 0;
    for (int i = 0; i < USB_BRIDGE_SLOTS; i++) {
        Slot& sl = st->slot[i];
        if (!sl.buf) continue;
        total += sl.cap;
        nrec++;
    }
    for (int i = 0; i < USB_BRIDGE_EPS; i++) {
        Ep& ep = st->ep[i];
        if (!ep.ring) continue;
        total += 4096;
        nrec++;
    }
    if (!nrec || nrec > USB_BRIDGE_SLOTS + USB_BRIDGE_EPS) return false;
    uint8_t* sh = (uint8_t*)PMM::AllocBytes(total);
    if (!sh) return false;
    bt_fill(sh, pattern, total);
    int n = 0;
    uint32_t off = 0;
    for (int i = 0; i < USB_BRIDGE_SLOTS; i++) {
        Slot& sl = st->slot[i];
        if (!sl.buf) continue;
        uint8_t state = __atomic_load_n(&sl.state, __ATOMIC_ACQUIRE);
        bool pat = state != S_INFLIGHT;
        if (pat) bt_fill(sl.buf, pattern, sl.cap);
        g_bt_rec[n].ptr = sl.buf;
        g_bt_rec[n].len = sl.cap;
        g_bt_rec[n].off = off;
        g_bt_rec[n].ring = false;
        g_bt_rec[n].pattern = pat;
        g_bt_rec[n].held = false;
        off += sl.cap;
        n++;
    }
    for (int i = 0; i < USB_BRIDGE_EPS; i++) {
        Ep& ep = st->ep[i];
        if (!ep.ring) continue;
        g_bt_rec[n].ptr = (uint8_t*)ep.ring;
        g_bt_rec[n].len = 4096;
        g_bt_rec[n].off = off;
        g_bt_rec[n].ring = true;
        g_bt_rec[n].pattern = false;
        g_bt_rec[n].held = false;
        off += 4096;
        n++;
    }
    g_bt_nrec = n;
    g_bt_shadow = sh;
    g_bt_shadow_cap = total;
    g_bt_eps_stopped = 0;
    g_bt_slots_returned = 0;
    g_bt_ready = false;
    g_bt_arm_as_hi = (uint32_t)(as >> 32);
    g_bt_hold = true;
    return true;
}

bool UsbBridge::TestCaptureReady() {
    return __atomic_load_n(&g_bt_ready, __ATOMIC_ACQUIRE);
}

void UsbBridge::TestCheck(TestResult* out) {
    if (!out) return;
    zero(out, sizeof(*out));
    out->endpoints_stopped = g_bt_eps_stopped;
    out->slots_returned = g_bt_slots_returned;
    out->records = (uint32_t)g_bt_nrec;
    if (!g_bt_shadow) return;
    uint32_t changed = 0;
    uint32_t in_use = 0;
    for (int b = 0; b < USB_BRIDGE_DEVS; b++) {
        State& st = g_st[b];
        if (!st.used) continue;
        for (int i = 0; i < USB_BRIDGE_SLOTS; i++)
            if (st.slot[i].buf) in_use++;
    }
    out->slots_in_use = in_use;
    for (int i = 0; i < g_bt_nrec; i++) {
        BtTestRec& r = g_bt_rec[i];
        if (!r.held || !r.ptr || r.off + r.len > g_bt_shadow_cap) {
            changed += 1;
            continue;
        }
        const uint8_t* sh = g_bt_shadow + r.off;
        for (uint32_t k = 0; k < r.len; k++)
            if (r.ptr[k] != sh[k]) changed++;
    }
    out->bytes_changed = changed;
    out->valid = true;
}

void UsbBridge::TestReleaseHeld() {
    if (g_bt_shadow) { PMM::FreeBytes(g_bt_shadow, g_bt_shadow_cap); g_bt_shadow = nullptr; }
    for (int i = 0; i < g_bt_nrec; i++) {
        BtTestRec& r = g_bt_rec[i];
        if (r.held && r.ptr) PMM::FreeBytes(r.ptr, r.len);
        r.ptr = nullptr;
        r.held = false;
    }
    g_bt_nrec = 0;
    g_bt_shadow_cap = 0;
    g_bt_hold = false;
    g_bt_ready = false;
    g_bt_eps_stopped = 0;
    g_bt_slots_returned = 0;
}

uint32_t UsbBridge::TestSlotsInUse(uint64_t as) {
    SpinLockGuard g(g_lock);
    State* st = by_as(as);
    if (!st) return 0;
    uint32_t n = 0;
    for (int i = 0; i < USB_BRIDGE_SLOTS; i++)
        if (st->slot[i].buf) n++;
    return n;
}

uint32_t UsbBridge::TestInFlightIn(uint64_t as) {
    SpinLockGuard g(g_lock);
    State* st = by_as(as);
    if (!st) return 0;
    uint32_t n = 0;
    for (int i = 0; i < USB_BRIDGE_SLOTS; i++) {
        Slot& sl = st->slot[i];
        if (__atomic_load_n(&sl.state, __ATOMIC_ACQUIRE) != S_INFLIGHT) continue;
        if (sl.kind == UB_INTR_IN || sl.kind == UB_BULK_IN || sl.kind == UB_ISOCH_IN) n++;
    }
    return n;
}

void UsbBridge::OnDeviceGone(int ctl, int idx) {
    for (int b = 0; b < USB_BRIDGE_DEVS; b++) {
        State& st = g_st[b];
        if (!st.used || st.gid != ctl * USB_MAX_DEVICES + idx) continue;
        SpinLockGuard g(g_lock);
        st.gone = true;
        for (int i = 0; i < USB_BRIDGE_EPS; i++) st.ep[i].used = false;
        for (int i = 0; i < USB_BRIDGE_SLOTS; i++) {
            Slot& sl = st.slot[i];
            if (sl.state == S_INFLIGHT || sl.state == S_QUEUED) done(sl, -19, 0);
        }
        if (g_trace) {
            int slots = 0, eps = 0;
            for (int i = 0; i < USB_BRIDGE_SLOTS; i++) if (st.slot[i].buf) slots++;
            for (int i = 0; i < USB_BRIDGE_EPS; i++) if (st.ep[i].ring) eps++;
            SerialLogger::Log("[usbbr] gone slots="); SerialLogger::LogDec(slots);
            SerialLogger::Log(" eps="); SerialLogger::LogDec(eps);
            SerialLogger::Log("\r\n");
        }
    }
}
uint32_t UsbBridge::ReattachCount() { return __atomic_load_n(&g_reattach, __ATOMIC_ACQUIRE); }

void UsbBridge::TestDump(uint64_t as) {
    SpinLockGuard g(g_lock);
    State* st = by_as(as);
    if (!st) { SerialLogger::Log("[usbbr] dump no state\r\n"); return; }
    for (int i = 0; i < USB_BRIDGE_SLOTS; i++) {
        Slot& sl = st->slot[i];
        if (!sl.buf) continue;
        SerialLogger::Log("[usbbr] slot "); SerialLogger::LogDec(i);
        SerialLogger::Log(" state="); SerialLogger::LogDec((int)sl.state);
        SerialLogger::Log(" kind="); SerialLogger::LogDec((int)sl.kind);
        SerialLogger::Log(" ep="); SerialLogger::LogDec((int)sl.ep);
        SerialLogger::Log(" trb="); SerialLogger::LogDec((int)(sl.trb_phys[0] & 0xffffffffu));
        SerialLogger::Log("\r\n");
    }
    for (int i = 0; i < USB_BRIDGE_EPS; i++) {
        Ep& ep = st->ep[i];
        if (!ep.ring) continue;
        SerialLogger::Log("[usbbr] ep "); SerialLogger::LogDec(i);
        SerialLogger::Log(" dci="); SerialLogger::LogDec((int)ep.dci);
        SerialLogger::Log(" idx="); SerialLogger::LogDec(ep.idx);
        SerialLogger::Log(" cyc="); SerialLogger::LogDec(ep.cycle ? 1 : 0);
        SerialLogger::Log(" stop="); SerialLogger::LogDec(ep.stopped ? 1 : 0);
        const USBDeviceRuntime* ur = USB::GidRuntime(st->gid);
        if (ur && ur->device_ctx) {
            const uint32_t* oc = (const uint32_t*)(ur->device_ctx + (uint32_t)ep.dci * USB::S->x_ctx_stride);
            SerialLogger::Log(" xstate="); SerialLogger::LogDec((int)(oc[0] & 7));
        }
        SerialLogger::Log("\r\n");
    }
}

bool UsbBridge::SelfTest() {
    int c = USB::ControllerCount();
    if (c >= USB_MAX_CTL) return false;
    static XhciState saved_x;
    static xHCI_TRB evring[USB_EVENT_TRBS] __attribute__((aligned(64)));
    static xHCI_TRB cmdring[USB_RING_TRBS] __attribute__((aligned(64)));
    static xHCI_TRB ep0ring[USB_RING_TRBS] __attribute__((aligned(64)));
    static xHCI_TRB ring1[USB_RING_TRBS] __attribute__((aligned(64)));
    static xHCI_TRB ring2[USB_RING_TRBS] __attribute__((aligned(64)));
    static uint8_t inctx[4096] __attribute__((aligned(64)));
    static uint8_t devctx[4096] __attribute__((aligned(64)));
    static uint8_t mmio[4096] __attribute__((aligned(64)));
    static State saved_st;
    saved_st = g_st[0];
    saved_x = USB::g_xs[c];
    int saved_nctl = USB::S ? (int)(USB::g_xs - USB::S) : 0;
    (void)saved_nctl;
    int old_nctl = USB::g_nctl;
    XhciState* sv = USB::S;
    XhciState& fx = USB::g_xs[c];
    zero(&fx, sizeof(fx));
    zero(evring, sizeof(evring));
    zero(cmdring, sizeof(cmdring));
    zero(ep0ring, sizeof(ep0ring));
    zero(ring1, sizeof(ring1));
    zero(ring2, sizeof(ring2));
    zero(inctx, sizeof(inctx));
    zero(devctx, sizeof(devctx));
    zero(mmio, sizeof(mmio));
    fx.x_detected = true;
    fx.x_bar0 = mmio;
    fx.x_cap_length = 0x40;
    fx.x_ctx_stride = 32;
    fx.x_event_ring = evring;
    fx.x_event_ring_idx = 0;
    fx.x_event_ccs = true;
    fx.x_cmd_ring = cmdring;
    fx.x_cmd_ring_idx = 0;
    fx.x_cmd_cycle = true;
    USB::g_nctl = c + 1;
    int idx = 0;
    int gid = c * USB_MAX_DEVICES + idx;
    USBDeviceRuntime& rt = fx.x_runtime[idx];
    rt.in_use = true;
    rt.slot = 1;
    rt.input_ctx = inctx;
    rt.device_ctx = devctx;
    rt.ep0_ring = ep0ring;
    rt.ep0_idx = 0;
    rt.ep0_cycle = true;
    ep0ring[USB_RING_TRBS - 1].parameter = KernelPhysOf(ep0ring);
    ep0ring[USB_RING_TRBS - 1].control = TRB_TYPE(TRB_LINK) | TRB_ENT;
    static const uint8_t cfgd[] = {
        9, 2, 57, 0, 2, 1, 0, 0x80, 50,
        9, 4, 0, 0, 1, 0xFF, 0, 0, 0,
        7, 5, 0x01, 0x02, 64, 0, 0,
        9, 4, 0, 1, 1, 0xFF, 0, 0, 0,
        7, 5, 0x82, 0x02, 0x00, 0x02, 0,
        9, 4, 1, 0, 1, 0xFF, 0, 0, 0,
        7, 5, 0x83, 0x03, 8, 0, 8,
    };
    USB::TestSetControlData(c, idx, cfgd, (int)sizeof(cfgd));
    static xHCI_TRB rb1[USB_RING_TRBS] __attribute__((aligned(64)));
    static xHCI_TRB rb2[USB_RING_TRBS] __attribute__((aligned(64)));
    zero(rb1, sizeof(rb1)); zero(rb2, sizeof(rb2));
    State& st = g_st[0];
    zero(&st, sizeof(st));
    st.used = true;
    st.as = 0x55AA55AAull;
    st.gid = gid;
    st.want = USB_BRIDGE_UVC;
    st.ep[0].used = true; st.ep[0].addr = 0x01; st.ep[0].dci = 2; st.ep[0].type = 2;
    st.ep[0].mps = 64; st.ep[0].ring = rb1; st.ep[0].idx = 3; st.ep[0].cycle = false;
    st.ep[1].used = true; st.ep[1].addr = 0x83; st.ep[1].dci = 7; st.ep[1].type = 3;
    st.ep[1].mps = 8; st.ep[1].ring = rb2; st.ep[1].idx = 5; st.ep[1].cycle = false;
    uint32_t* kept_ctx = (uint32_t*)(inctx + (1 + 7) * 32);
    kept_ctx[2] = 0xDEADBEEFu;
    kept_ctx[3] = 0x55AA1234u;
    Slot& sl = st.slot[0];
    zero(&sl, sizeof(sl));
    sl.state = S_FILLING;
    sl.kind = UB_SET_ALT;
    sl.setup[0] = 0x01; sl.setup[1] = 0x0B; sl.setup[2] = 1; sl.setup[3] = 0;
    sl.setup[4] = 0; sl.setup[5] = 0;
    uint64_t cmdp[3] = { KernelPhysOf(&cmdring[0]), KernelPhysOf(&cmdring[1]), KernelPhysOf(&cmdring[2]) };
    uint32_t te = TRB_TYPE(TRB_TRANSFER_EVT) | (1u << 24) | (1u << 16) | TRB_CYCLE;
    uint32_t ctl = TRB_TYPE(TRB_CMD_COMPLETE) | TRB_CYCLE;
    for (int i = 0; i < 3; i++) {
        evring[i].parameter = 0;
        evring[i].status = (uint32_t)(TRB_CC_SUCCESS << 24);
        evring[i].control = te;
    }
    for (int i = 0; i < 3; i++) {
        evring[3 + i].parameter = cmdp[i];
        evring[3 + i].status = (uint32_t)(TRB_CC_SUCCESS << 24);
        evring[3 + i].control = ctl;
    }
    USB::S = &fx;
    RunSetAlt(0, 0);
    USB::S = sv;
    uint32_t* icc = (uint32_t*)inctx;
    bool ok = sl.status == 0 &&
              (icc[0] & (1u << 2)) && !(icc[1] & (1u << 2)) &&
              (icc[1] & (1u << 5)) && !(icc[0] & (1u << 5)) &&
              !(icc[0] & (1u << 7)) && !(icc[1] & (1u << 7)) &&
              kept_ctx[2] == 0xDEADBEEFu && kept_ctx[3] == 0x55AA1234u &&
              ep_by_addr(st, 0x01) < 0 && ep_by_addr(st, 0x82) >= 0 &&
              ep_by_addr(st, 0x83) == 1 && st.ep[1].idx == 5 && !st.ep[1].cycle;
    // re-selecting the same alternate keeps the endpoint that is already there
    bool same_ok = false;
    {
        zero(evring, sizeof(evring));
        zero(cmdring, sizeof(cmdring));
        fx.x_event_ring_idx = 0;
        fx.x_event_ccs = true;
        fx.x_cmd_ring_idx = 0;
        fx.x_cmd_cycle = true;
        for (int i = 0; i < 3; i++) {
            evring[i].parameter = 0;
            evring[i].status = (uint32_t)(TRB_CC_SUCCESS << 24);
            evring[i].control = te;
        }
        for (int i = 0; i < 3; i++) {
            evring[3 + i].parameter = KernelPhysOf(&cmdring[i]);
            evring[3 + i].status = (uint32_t)(TRB_CC_SUCCESS << 24);
            evring[3 + i].control = ctl;
        }
        sl.state = S_FILLING;
        sl.status = -999;
        sl.actual = 0;
        USB::S = &fx;
        RunSetAlt(0, 0);
        USB::S = sv;
        same_ok = sl.status == 0 && ep_by_addr(st, 0x82) >= 0 &&
                  (icc[0] & (1u << 5)) && (icc[1] & (1u << 5)) &&
                  !(icc[0] & (1u << 7)) && !(icc[1] & (1u << 7));
    }
    ok = ok && same_ok;
    // a cancelled transfer must not be completed when Stop Endpoint fails
    bool cancel_ok = false;
    {
        zero(evring, sizeof(evring));
        fx.x_event_ring_idx = 0;
        fx.x_event_ccs = true;
        fx.x_cmd_ring_idx = 0;
        fx.x_cmd_cycle = true;
        st.ep[1].cancel = true;
        st.ep[1].cancel_tries = 0;
        st.ep[1].cancel_next_ms = 0;
        Slot& cs = st.slot[1];
        zero(&cs, sizeof(cs));
        cs.state = S_INFLIGHT;
        cs.kind = UB_INTR_IN;
        cs.ep = 0x83;
        cs.buf = (uint8_t*)PMM::AllocBytes(4096);
        cs.cap = 4096;
        USB::S = &fx;
        RunCancel();
        cancel_ok = (cs.state == S_INFLIGHT) && st.ep[1].cancel && st.ep[1].cancel_tries == 1;
        if (cs.buf) PMM::FreeBytes(cs.buf, 4096);
        cs.buf = nullptr;
        USB::S = sv;
    }
    // after five failed stops a cancel must reset the endpoint and complete the slot
    bool cancel_reset_ok = false;
    {
        zero(evring, sizeof(evring));
        zero(cmdring, sizeof(cmdring));
        fx.x_event_ring_idx = 0;
        fx.x_event_ccs = true;
        fx.x_cmd_ring_idx = 0;
        fx.x_cmd_cycle = true;
        evring[0].parameter = KernelPhysOf(&cmdring[0]);
        evring[0].status = (4u << 24);
        evring[0].control = TRB_TYPE(TRB_CMD_COMPLETE) | TRB_CYCLE;
        evring[1].parameter = KernelPhysOf(&cmdring[1]);
        evring[1].status = (uint32_t)(TRB_CC_SUCCESS << 24);
        evring[1].control = TRB_TYPE(TRB_CMD_COMPLETE) | TRB_CYCLE;
        st.ep[1].cancel = true;
        st.ep[1].cancel_tries = 5;
        st.ep[1].cancel_next_ms = 0;
        Slot& cs = st.slot[1];
        zero(&cs, sizeof(cs));
        cs.state = S_INFLIGHT;
        cs.kind = UB_INTR_IN;
        cs.ep = 0x83;
        cs.buf = (uint8_t*)PMM::AllocBytes(4096);
        cs.cap = 4096;
        USB::S = &fx;
        RunCancel();
        USB::S = sv;
        cancel_reset_ok = cs.state == S_DONE && cs.status == -104 &&
                          ((cmdring[0].control >> 10) & 0x3F) == TRB_STOP_EP &&
                          ((cmdring[1].control >> 10) & 0x3F) == TRB_RESET_EP;
        if (cs.buf) PMM::FreeBytes(cs.buf, 4096);
        cs.buf = nullptr;
    }
    ok = ok && cancel_ok && cancel_reset_ok;
    for (int i = 0; i < USB_BRIDGE_EPS; i++) {
        xHCI_TRB* r = st.ep[i].ring;
        if (r && r != rb1 && r != rb2) PMM::FreeBytes(r, 4096);
    }
    USB::TestClearControlData(c, idx);
    g_st[0] = saved_st;
    USB::g_xs[c] = saved_x;
    USB::g_nctl = old_nctl;
    return ok;
}

void UsbBridge::SimulateGone(int want) {
    int gid = -1;
    {
        SpinLockGuard g(g_lock);
        for (int b = 0; b < USB_BRIDGE_DEVS; b++)
            if (g_st[b].used && !g_st[b].gone && g_st[b].want == want) { gid = g_st[b].gid; break; }
    }
    if (gid >= 0) OnDeviceGone(gid / USB_MAX_DEVICES, gid % USB_MAX_DEVICES);
}
