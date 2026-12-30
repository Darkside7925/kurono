//  KLD network backend: makes a Linux net_device running in a KLD driver
//  container the backend of Kurono's eth0.
//
//  The container owns the hardware (an unmodified upstream driver, e1000e
//  today). Kurono's TCP/IP stack keeps talking to the E1000:: facade exactly as
//  it does for the native e1000 and igc backends; when KldNet is the backend,
//  that facade forwards here:
//
//    TX  E1000::Send -> copy into a TX slot of the shared ring -> bump the
//        doorbell -> futex-wake the container's xmit thread (by physical key).
//        The container builds an sk_buff and calls the driver's
//        ndo_start_xmit.
//    RX  the driver's napi_gro_receive/netif_receive_skb copy the frame into an
//        RX slot; the container then issues NET_RX_KICK and this file drains the
//        ring into TCPStack under g_net_lock, in that syscall. The periodic
//        E1000::Poll() paths drain it too, so nothing depends on the kick.
//
//  The ring frames are broker-owned and read through the kernel identity map,
//  never through a user pointer. Lengths written by the container are
//  validated before use, and every frame is copied into a kernel buffer before
//  the stack parses it, so a container rewriting a slot mid-parse cannot change
//  what the stack already validated.
//
//  end

#include "kld_broker.h"
#include "../drivers/cpu_detect.h"
#include "pmm.h"   // PhysToVirt for the direct map
#include "../drivers/serial.h"
#include "../drivers/e1000.h"   // native link wins while standby
#include "../proc/spinlock.h"
#include "../proc/kernel_locks.h"
#include "../net/tcpip.h"
#include "../linux/linux_netbridge.h"
#include "../net/network.h"
#include "../net/dhcp.h"
#include "../system/hw_trial.h"

extern int LinuxSyscallFutexWakePhys(uint64_t phys_key, int max);

namespace KldNet {

namespace {

static inline uint64_t n1b_rdtsc() {
    uint32_t lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
static uint64_t n1b_hz() {
    uint64_t hz = CPUDetect::GetInfo().frequency.tsc_frequency;
    return hz ? hz : 1000000000ull;
}
static uint64_t g_n1b_t45_n, g_n1b_t45_sum, g_n1b_t45_max;
static uint64_t g_n1b_print_tsc, g_n1b_loud_tsc;

bool      g_wanted = false;
volatile bool g_attached = false;
volatile bool g_carrier = false;
uint64_t  g_as = 0;
uint64_t  g_ring_phys = 0;
RingHeader* g_hdr = nullptr;
uint8_t*  g_tx_base = nullptr;
uint8_t*  g_rx_base = nullptr;
uint8_t   g_mac[6] = {0};
void (*g_handler)(const uint8_t*, uint16_t) = nullptr;
Spinlock  g_tx_lock;
uint32_t  g_txs = KLD_NET_TX_SLOTS, g_rxs = KLD_NET_RX_SLOTS;   // this attach's counts
volatile uint16_t* g_tx_len = nullptr;
volatile uint16_t* g_rx_len = nullptr;
volatile uint64_t* g_rx_tsc = nullptr;
uint32_t  g_tx_count = 0, g_rx_count = 0, g_tx_bytes = 0, g_rx_bytes = 0;
uint32_t  g_rx_bad = 0;
uint8_t   g_rx_copy[KLD_NET_SLOT_BYTES];

}  // namespace

void SetWanted(bool on) { g_wanted = on; }
bool Wanted() { return g_wanted; }
// standby: a native wired nic stays the interface while its cable is in
static bool g_standby = false;
void SetStandby(bool on) { g_standby = on; }
bool Standby() { return g_standby; }
bool Attached() { return g_attached; }
bool LinkUp() {
    bool up = g_attached && g_carrier;
    // one-shot: the first time anyone observes the kld link as up.
    static bool s_seen = false;
    if (up && !s_seen) { s_seen = true; SerialLogger::Log("[kldnet] link-up observed by the stack\r\n"); }
    return up;
}
void GetMAC(uint8_t out[6]) { for (int i = 0; i < 6; i++) out[i] = g_mac[i]; }
void SetPacketHandler(void (*h)(const uint8_t*, uint16_t)) { g_handler = h; }
uint32_t TxCount() { return g_tx_count; }
uint32_t RxCount() { return g_rx_count; }
uint32_t TxBytes() { return g_tx_bytes; }
uint32_t RxBytes() { return g_rx_bytes; }
uint32_t RxDrops() { return g_hdr ? g_hdr->rx_drops : 0; }

int64_t Attach(uint64_t address_space, uint64_t ring_phys, const uint8_t mac[6], uint32_t tx_slots, uint32_t rx_slots) {
    if (g_attached) return KldBroker::KLD_EBUSY;
    RingHeader* h = (RingHeader*)PMM::PhysToVirt(ring_phys);
    // the broker zeroed these frames; the kernel initializes the header so the
    // container cannot pick the geometry.
    h->magic = KLD_NET_MAGIC;
    g_txs = tx_slots;
    g_rxs = rx_slots;
    h->tx_slots = tx_slots;
    h->rx_slots = rx_slots;
    h->early_kick = rx_slots > KLD_NET_OLD_RX_SLOTS ? KLD_NET_EARLY_KICK : 0;
    g_tx_len = (volatile uint16_t*)((uint8_t*)h + sizeof(RingHeader));
    g_rx_len = g_tx_len + tx_slots;
    g_rx_tsc = (volatile uint64_t*)(((uintptr_t)(g_rx_len + rx_slots) + 7) & ~(uintptr_t)7);
    h->slot_bytes = KLD_NET_SLOT_BYTES;
    h->tx_prod = h->tx_cons = h->rx_prod = h->rx_cons = 0;
    h->tx_doorbell = 0;
    g_hdr = h;
    g_tx_base = (uint8_t*)PMM::PhysToVirt(ring_phys + 4096);
    g_rx_base = g_tx_base + tx_slots * KLD_NET_SLOT_BYTES;
    g_ring_phys = ring_phys;
    g_as = address_space;
    for (int i = 0; i < 6; i++) g_mac[i] = mac[i];
    g_carrier = false;
    __atomic_store_n(&g_attached, true, __ATOMIC_RELEASE);
    // TCPStack captured a mac at boot (before the container existed).
    if (!g_standby) TCPStack::SetMAC(g_mac);   // standby: RefreshLink moves the mac
    SerialLogger::Log("[kldnet] eth0 backend = KLD container, mac ");
    const char* hx = "0123456789abcdef";
    for (int i = 0; i < 6; i++) {
        char b[4] = { hx[g_mac[i] >> 4], hx[g_mac[i] & 15], (char)(i < 5 ? ':' : 0), 0 };
        SerialLogger::Log(b);
    }
    SerialLogger::Log("\r\n");
    return KldBroker::KLD_OK;
}

void Detach(uint64_t address_space) {
    if (!g_attached || g_as != address_space) return;
    SpinLockGuard g(g_tx_lock);
    __atomic_store_n(&g_attached, false, __ATOMIC_RELEASE);
    g_carrier = false;
    g_hdr = nullptr;
    SerialLogger::Log("[kldnet] eth0 backend detached (container gone)\r\n");
}

int64_t SetCarrier(uint64_t address_space, bool on) {
    if (!g_attached || g_as != address_space) return KldBroker::KLD_EPERM;
    if (g_carrier != on) {
        g_carrier = on;
        SerialLogger::Log(on ? "[kldnet] carrier ON (from the linux driver)\r\n"
                             : "[kldnet] carrier OFF (from the linux driver)\r\n");
    }
    if (on) {
        const char* fam = KldBroker::FamilyOfAddressSpace(address_space);
        if (fam && HwTrial::Known(fam))
            HwTrial::Healthy(fam);
    }
    return KldBroker::KLD_OK;
}

bool Send(const uint8_t* data, uint16_t len) {
    if (!g_attached || !data || len == 0 || len > KLD_NET_SLOT_BYTES) return false;
    uint64_t wake = 0;
    {
        SpinLockGuard g(g_tx_lock);
        RingHeader* h = g_hdr;
        if (!h) return false;
        uint32_t prod = h->tx_prod;
        uint32_t cons = __atomic_load_n(&h->tx_cons, __ATOMIC_ACQUIRE);
        if (prod - cons >= g_txs) {
            h->tx_drops++;
            return false;
        }
        uint32_t slot = prod % g_txs;
        uint8_t* dst = g_tx_base + slot * KLD_NET_SLOT_BYTES;
        for (uint16_t i = 0; i < len; i++) dst[i] = data[i];
        g_tx_len[slot] = len;
        __atomic_store_n(&h->tx_prod, prod + 1, __ATOMIC_RELEASE);
        __atomic_fetch_add(&h->tx_doorbell, 1u, __ATOMIC_RELEASE);
        wake = g_ring_phys + __builtin_offsetof(RingHeader, tx_doorbell);
        g_tx_count++;
        g_tx_bytes += len;
    }
    LinuxSyscallFutexWakePhys(wake, 1);
    return true;
}

// drain the rx ring into the handler. callers hold g_net_lock (the same rule as
// the native E1000::Poll).
void Poll() {
    if (!__atomic_load_n(&g_attached, __ATOMIC_ACQUIRE)) return;
    RingHeader* h = g_hdr;
    if (!h) return;
    uint32_t budget = g_rxs;
    while (budget--) {
        uint32_t cons = h->rx_cons;
        uint32_t prod = __atomic_load_n(&h->rx_prod, __ATOMIC_ACQUIRE);
        if (cons == prod) break;
        if (prod - cons > g_rxs) {
            // a container that lies about its producer index gets resynced, not
            // trusted.
            g_rx_bad++;
            __atomic_store_n(&h->rx_cons, prod, __ATOMIC_RELEASE);
            break;
        }
        uint32_t slot = cons % g_rxs;
        uint64_t t4 = g_rx_tsc[slot];   // 0 unless kurono.kld.stats=1
        uint32_t len = g_rx_len[slot];
        uint64_t t5 = t4 ? n1b_rdtsc() : 0;
        if (t4 && t5 > t4) {
            uint64_t d = t5 - t4;
            g_n1b_t45_n++;
            g_n1b_t45_sum += d;
            if (d > g_n1b_t45_max) g_n1b_t45_max = d;
            uint64_t hz = n1b_hz();
            if (d > hz / 2 && t5 - g_n1b_loud_tsc > hz) {
                g_n1b_loud_tsc = t5;
                SerialLogger::Log("[lx_n1b] hop t4-t5 ");
                SerialLogger::LogDec((int)(d * 1000000ull / hz));
                SerialLogger::Log("us frame=");
                SerialLogger::LogDec((int)g_rx_count);
                SerialLogger::Log("\r\n");
            }
            if (t5 - g_n1b_print_tsc > hz * 5) {
                g_n1b_print_tsc = t5;
                SerialLogger::Log("[lx_n1b] kernel irqs=");
                SerialLogger::LogDec((int)KldBroker::N1bIrqs());
                SerialLogger::Log(" wakes=");
                SerialLogger::LogDec((int)KldBroker::N1bWakes());
                SerialLogger::Log(" n1c=");
                SerialLogger::LogDec((int)KldBroker::N1cCalls());
                SerialLogger::Log("/");
                SerialLogger::LogDec((int)KldBroker::N1cFound());
                SerialLogger::Log("/");
                SerialLogger::LogDec((int)KldBroker::N1cNone());
                SerialLogger::Log("/");
                SerialLogger::LogDec((int)KldBroker::N1cNotRun());
                SerialLogger::Log(" t4-t5 n=");
                SerialLogger::LogDec((int)g_n1b_t45_n);
                SerialLogger::Log(" avg=");
                SerialLogger::LogDec((int)(g_n1b_t45_n ? g_n1b_t45_sum * 1000000ull / g_n1b_t45_n / hz : 0));
                SerialLogger::Log("us max=");
                SerialLogger::LogDec((int)(g_n1b_t45_max * 1000000ull / hz));
                SerialLogger::Log("us\r\n");
            }
        }
        bool deliver = !(g_standby && E1000::NativeLink());
        if (len >= 14 && len <= KLD_NET_SLOT_BYTES) {
            if (deliver) {
                const uint8_t* src = g_rx_base + slot * KLD_NET_SLOT_BYTES;
                for (uint32_t i = 0; i < len; i++) g_rx_copy[i] = src[i];
                g_rx_count++;
                g_rx_bytes += len;
                if (g_handler) g_handler(g_rx_copy, (uint16_t)len);
            }
        } else if (deliver) {
            g_rx_bad++;
        }
        __atomic_store_n(&h->rx_cons, cons + 1, __ATOMIC_RELEASE);
    }
}

int64_t RxKick(uint64_t address_space) {
    if (!g_attached || g_as != address_space) return KldBroker::KLD_EPERM;
    {
        SpinLockCpuGuard g(g_net_lock);
        if (TCPStack::IsUp()) TCPStack::Tick();   // drains via E1000::Poll + timers
        else Poll();
    }
    // hand the drained rx to any parked poller now, outside the net lock (the
    // same order the network process uses).
    LinuxNetBridge::WakeRxPollers();
    return KldBroker::KLD_OK;
}

// the network loop body is driven from a preemptive ring-3 thread so eth0 stays
// alive while the kernel processes are starved. dhcp and link refresh run under g_net_lock.
int64_t Tick(uint64_t address_space) {
    if (!g_attached || g_as != address_space) return KldBroker::KLD_EPERM;
    {
        SpinLockCpuGuard g(g_net_lock);
        if (TCPStack::IsUp()) TCPStack::Tick();
        else Poll();
    }
    LinuxNetBridge::WakeRxPollers();
    {
        SpinLockCpuGuard g(g_net_lock);
        Network::RefreshLink();
        Dhcp::Tick();
    }
    WiFi::Tick();
    KldBroker::LineTick();
    LinuxNetBridge::RefreshFromKernel();
    return KldBroker::KLD_OK;
}

}  // namespace KldNet

// end of file.
