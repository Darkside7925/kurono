//  kurono os - realtek rtw pcie wifi radio driver
//  see wifi_rtw.h. implements Ieee80211::WifiRadioOps for rtl8821ce / rtl8723be
//  / rtl8822ce / rtl8812ae. original kurono code; hardware behaviour re-derived
//  from linux rtw88 + rtlwifi (each block cites its ref).

#include "wifi_rtw.h"
#include "wifi_dev.h"
#include "serial.h"
#include "timer.h"
#include "../kernel/pmm.h"
#include "../kernel/kimage.h"   // KernelPhysOf: direct-map pointers -> dma address
#include "../kernel/vmm.h"
#include "../net/ieee80211.h"
#include "../fs/kvfs.h"

namespace WifiRtw {

// the realtek register map is stable across the family, apart from power sequence and phy.

// system control (ref: rtw88 reg.h REG_SYS_*)
#define REG_SYS_FUNC_EN      0x0002   // function enable (mac/bb/usb reset bits)
#define REG_APS_FSMCO        0x0004   // power-state fsm control
#define REG_SYS_CLK_CTRL     0x0008   // system clock enable
#define REG_9346CR           0x000A   // eeprom/efuse command + autoload-done
#define REG_EE_VPD           0x000C
#define REG_AFE_MISC         0x0010   // analog-front-end misc
#define REG_SPS0_CTRL        0x0011
#define REG_SPS_OCP_CFG      0x0018
#define REG_RSV_CTRL         0x001C   // protection for the power-seq regs
#define REG_RF_CTRL          0x001F   // rf enable / reset
#define REG_LDOA15_CTRL      0x0020
#define REG_LDOV12D_CTRL     0x0021
#define REG_AFE_XTAL_CTRL    0x0024   // crystal control
#define REG_AFE_PLL_CTRL     0x0028   // pll control
#define REG_MAC_PHY_CTRL     0x002C
#define REG_EFUSE_CTRL       0x0030   // efuse access (mac is in the efuse/otp)
#define REG_PWR_DATA         0x0038
#define REG_CAL_TIMER        0x003C
#define REG_GPIO_MUXCFG      0x0040
#define REG_LEDCFG0          0x004C
#define REG_HSIMR            0x0058   // host-system interrupt mask
#define REG_HSISR            0x005C
#define REG_MULTI_FUNC_CTRL  0x0068

// mac sub-system + 8051 firmware control (ref: rtw88 fw.c / rtlwifi)
#define REG_CR               0x0100   // mac function-enable (the big "cr" reg)
#define REG_PBP              0x0104   // page-boundary of rx/tx fifo
#define REG_TRXDMA_CTRL      0x010C   // dma engine enable + queue->page map
#define REG_TRXFF_BNDY       0x0114   // tx/rx fifo boundary
#define REG_LLT_INIT         0x01E0   // link-list-table init access port
#define REG_MCUFW_CTRL       0x0080   // 8051 firmware control + ready flag
#define REG_MCU_TST_CFG      0x0084
#define REG_HMETFR           0x01CC   // h2c metadata "fire" trigger
#define REG_HMEBOX_0         0x01D0   // h2c command mailbox 0
#define REG_HMEBOX_1         0x01D4
#define REG_HMEBOX_2         0x01D8
#define REG_HMEBOX_3         0x01DC

// fifo / page-control (ref: rtw88 mac.c rtw_mac_init / rtlwifi _init_queue)
#define REG_RQPN             0x0200   // reserved-queue page numbers (lo prio)
#define REG_FIFOPAGE         0x0204   // tx fifo page allocation
#define REG_DWBCN0_CTRL      0x0208   // beacon dma control
#define REG_TDECTRL          0x0208
#define REG_RQPN_NPQ         0x0214   // normal-priority-queue page count
#define REG_AUTO_LLT         0x0224   // auto link-list-table build trigger

// pci dma ring base-address + index regs (ref: rtw88 pci.c rtw_pci_reset_trx_ring)
//  each tx queue and the rx queue has a 64-bit ring base + a host/dma index pair.
//  the bcn/high/mgmt/vo/vi/be/bk queues map to tx priorities; rxq is the rx ring.
//  (the rtl8723/8812 rtlwifi layout differs slightly but uses the same 0x03xx
//  window - these are the rtw88 offsets, cited per-use.)
#define REG_PCIE_CTRL        0x0300
#define REG_INT_MIG          0x0304   // interrupt migration (coalescing)
#define REG_BCNQ_DESA        0x0308   // beacon queue desc-ring base addr (64-bit)
#define REG_HQ_DESA          0x0310   // high queue
#define REG_MGQ_DESA         0x0318   // mgmt queue
#define REG_VOQ_DESA         0x0320   // voice
#define REG_VIQ_DESA         0x0328   // video
#define REG_BEQ_DESA         0x0330   // best-effort
#define REG_BKQ_DESA         0x0338   // background
#define REG_RX_DESA          0x0340   // rx queue desc-ring base addr (64-bit)
#define REG_PCIE_HRPWM       0x0361
#define REG_PCIE_HCPWM       0x0363

// per-queue host write-index regs
#define REG_MGQ_TXBD_IDX     0x03A4   // mgmt queue host index
#define REG_VOQ_TXBD_IDX     0x03AC
#define REG_VIQ_TXBD_IDX     0x03B4
#define REG_BEQ_TXBD_IDX     0x03BC
#define REG_BKQ_TXBD_IDX     0x03C4
#define REG_RXQ_RXBD_IDX     0x03D4   // rx queue host/dma index pair

// interrupt status/mask (ref: rtw88 pci.c IMR_* / rtlwifi)
#define REG_HIMR0            0x00B0   // interrupt mask 0
#define REG_HISR0            0x00B4   // interrupt status 0
#define REG_HIMR1            0x00B8
#define REG_HISR1            0x00BC

// receive-config + address filters (ref: rtw88/rtlwifi REG_RCR/REG_MAR)
#define REG_CR_EXT          0x0102
#define REG_MAR             0x0620    // multicast address filter (8 bytes)
#define REG_MACID           0x0610    // sta self mac (6 bytes)
#define REG_BSSID           0x0618    // bssid we joined (6 bytes)
#define REG_RCR             0x0608    // receive config register
#define REG_RXFLTMAP0       0x06A0    // mgmt frame rx filter
#define REG_RXFLTMAP1       0x06A2    // ctrl frame rx filter
#define REG_RXFLTMAP2       0x06A4    // data frame rx filter
#define REG_RX_PKT_LIMIT    0x060C
#define REG_RX_DRVINFO_SZ   0x060F

// phy / rf channel (ref: rtw88 phy.c / rtlwifi REG_CCK0/REG_RF)
#define REG_CCK_CHECK       0x0454    // 2.4ghz cck-only marker
#define REG_FPGA0_RFMOD     0x0800    // bb ofdm/cck mode
#define REG_CCKAGC          0x0A00
#define REG_OFDM_AGC        0x0C00
#define rRfChannel          0x18      // rf reg 0x18 = channel select

// bit definitions used in the bring-up
// REG_CR (0x0100) function-enable bits (ref: rtw88 reg.h BIT_* of REG_CR)
#define CR_HCI_TXDMA_EN     (1u << 0)
#define CR_HCI_RXDMA_EN     (1u << 1)
#define CR_TXDMA_EN         (1u << 2)
#define CR_RXDMA_EN         (1u << 3)
#define CR_PROTOCOL_EN      (1u << 4)
#define CR_SCHEDULE_EN      (1u << 5)
#define CR_MACTXEN          (1u << 6)
#define CR_MACRXEN          (1u << 7)
#define CR_ENSWBCN          (1u << 8)
#define CR_CALTMR_EN        (1u << 10)

// REG_MCUFW_CTRL (0x0080) (ref: rtw88 fw.c)
#define MCUFW_RAM_DL_SEL    (1u << 7)   // select ram (vs rom) download
#define MCUFW_FWDL_EN       (1u << 0)   // enable firmware download path
#define MCUFW_RDY           (1u << 18)  // on-chip cpu signalled "ready" (per chip)
#define MCUFW_WINTINI_RDY   (1u << 6)   // firmware init complete

// REG_SYS_FUNC_EN (0x0002)
#define FEN_CPUEN           (1u << 2)   // 8051 cpu core enable
#define FEN_BBRSTB          (1u << 0)
#define FEN_BB_GLB_RSTN     (1u << 1)

// efuse/eeprom autoload (REG_9346CR 0x000A)
#define EEPROM_EN           (1u << 5)
#define EEPROM_BOOT         (1u << 4)
#define AUTOLOAD_OK         (1u << 1)   // autoload checksum ok

// rcr (0x0608) receive-config bits (ref: rtw88 reg.h BIT_*RCR)
#define RCR_AAP             (1u << 0)   // accept all physical-address frames
#define RCR_APM             (1u << 1)   // accept frames addr'd to my mac
#define RCR_AM              (1u << 2)   // accept multicast
#define RCR_AB              (1u << 3)   // accept broadcast
#define RCR_CBSSID_DATA     (1u << 4)   // check bssid for data frames
#define RCR_CBSSID_BCN      (1u << 5)   // check bssid for beacon/probe
#define RCR_APP_PHYST_RXFF  (1u << 9)   // append phy-status to rx fifo (signal!)
#define RCR_APP_FCS         (1u << 31)  // keep fcs in the rx buffer
#define RCR_HTC_LOC_CTRL    (1u << 14)

// h2c command ids the firmware understands (ref: rtw88 fw.c H2C_*)
#define H2C_SET_CHANNEL     0x59        // UNSURE: differs per chip fw abi
#define H2C_MEDIA_STATUS    0x01        // join/leave bss notify

// one ring for management tx and one for rx, each with descriptors and payload in
// host memory. the data queues wait for a data path.
#define RTW_RING_SZ        128         // descriptors per ring (power of two)
#define RTW_TXBD_BYTES     16          // a tx buffer-descriptor is 4 dwords
#define RTW_RXBD_BYTES     16          // an rx buffer-descriptor is 4 dwords
#define RTW_TXDESC_BYTES   48          // the realtek tx descriptor header
#define RTW_RXDESC_BYTES   24          // the realtek rx descriptor header
#define RTW_BUF_BYTES      2048        // per-slot payload buffer (one mpdu)

// the realtek tx descriptor header (the first 40-48 bytes of every tx packet).
//  ref: rtw88 tx.c rtw_tx_fill_tx_desc + the txdesc bit layout. it is a packed
//  array of little-endian dwords with bitfields; we expose just the fields the
//  bring-up sets (length, queue-select, mac-id, sequence, raw-mode). the rest
//  default to zero (hardware rate control, no aggregation).
struct RtwTxDesc {
    uint32_t dw[12];                   // 48 bytes = 12 dwords
} __attribute__((packed));

// a pci tx/rx buffer-descriptor: {length, address-low, address-high, ...}.
//  ref: rtw88 pci.c struct rtw_pci_tx_buffer_desc.
struct RtwBufDesc {
    uint16_t buf_size;                 // bytes in this segment
    uint16_t info;                     // own/ls/fs flags, packed
    uint32_t dma_low;                  // payload phys addr low 32
    uint32_t dma_high;                 // payload phys addr high 32
    uint32_t reserved;
} __attribute__((packed));

// per-queue ring state (host side)
struct RtwRing {
    RtwBufDesc* bd;                    // the buffer-descriptor array (dma)
    uint64_t    bd_phys;               // its physical base
    uint8_t*    buf;                   // contiguous payload buffers (dma)
    uint64_t    buf_phys;              // payload base phys
    uint32_t    host_idx;              // next slot we will write
    uint32_t    hw_idx;                // last slot hardware consumed
};

// chip identity (drives which power-seq / fw we use)
enum RtwChip {
    RTW_CHIP_UNKNOWN = 0,
    RTW_CHIP_8821C,   // rtl8821ce
    RTW_CHIP_8723B,   // rtl8723be
    RTW_CHIP_8822C,   // rtl8822ce
    RTW_CHIP_8812A,   // rtl8812ae
};

// driver private state (the WifiRadioOps `ctx`)
struct RtwState {
    const WifiDevice* dev;
    RtwChip   chip;
    bool      mmio_ok;
    bool      fw_loaded;
    bool      started;
    int       channel;
    int       last_rssi;               // dBm, from rx phy-status
    uint8_t   bssid[6];
    char      ssid[33];

    RtwRing   tx;                       // single mgmt/data tx ring
    RtwRing   rx;                       // rx ring
    bool      rings_ok;
};

static RtwState g_state;
static bool     g_registered = false;
static Ieee80211::WifiRadioOps g_ops;   // the vtable we register

// tiny logging helpers
static void log(const char* s) { SerialLogger::Log(s); }
static void logx(const char* s, uint32_t v) {
    SerialLogger::Log(s); SerialLogger::LogHex(v); SerialLogger::Log("\r\n");
}

// WifiDev is 32-bit only, so realtek's byte and word accesses go through the mapped window.
static inline volatile uint8_t* mmio() { return g_state.dev ? g_state.dev->mmio : nullptr; }
static inline bool reg_ok(uint32_t off, uint32_t w) {
    return g_state.mmio_ok && g_state.dev && (off + w) <= g_state.dev->bar0_size;
}

static uint8_t  r8 (uint32_t off) { return reg_ok(off,1) ? *(volatile uint8_t *)(mmio()+off) : 0xFF; }
static uint16_t r16(uint32_t off) { return reg_ok(off,2) ? *(volatile uint16_t*)(mmio()+off) : 0xFFFF; }
static uint32_t r32(uint32_t off) { return WifiDev::RegRead(off); }
static void     w8 (uint32_t off, uint8_t  v) { if (reg_ok(off,1)) *(volatile uint8_t *)(mmio()+off) = v; }
static void     w16(uint32_t off, uint16_t v) { if (reg_ok(off,2)) *(volatile uint16_t*)(mmio()+off) = v; }
static void     w32(uint32_t off, uint32_t v) { WifiDev::RegWrite(off, v); }

// poll a 32-bit reg until (read & mask) == want, or timeout_ms elapses. uses the
// pit-polled real-ms clock so it works under the cooperative scheduler.
static bool poll32(uint32_t off, uint32_t mask, uint32_t want, uint32_t timeout_ms) {
    uint32_t start = Timer::GetTicks();
    for (;;) {
        if ((r32(off) & mask) == want) return true;
        if (Timer::GetTicks() - start > timeout_ms) return false;
        Timer::WaitMs(1);
    }
}
static bool poll8(uint32_t off, uint8_t mask, uint8_t want, uint32_t timeout_ms) {
    uint32_t start = Timer::GetTicks();
    for (;;) {
        if ((r8(off) & mask) == want) return true;
        if (Timer::GetTicks() - start > timeout_ms) return false;
        Timer::WaitMs(1);
    }
}

// the realtek power-on sequence is a list of masked register writes plus poll and
// delay. the card-enable list brings the mac and the 8051 out of reset.
enum PwrCmd { PWR_WRITE, PWR_POLL, PWR_DELAY_US, PWR_DELAY_MS, PWR_END };
struct PwrStep {
    uint8_t  cmd;
    uint16_t off;     // byte register offset
    uint8_t  mask;    // which bits this step touches
    uint8_t  val;     // value (for WRITE: the bits to set within mask; POLL: expected)
};

// card-enable flow (power up). this is the common shape across rtl8821c/8822c
//  and the 8723b/8812a; bytes that vary per chip are flagged.
static const PwrStep kPwrOn[] = {
    // 1. disable the power-seq register protection so the regs below take.
    { PWR_WRITE, REG_RSV_CTRL,    0xFF, 0x00 },                 // clear rsv_ctrl lock
    // 2. release the analog power-down: clear APFM_OFFMAC / wake from deep sleep.
    //    APS_FSMCO bit ~ APFM_OFFMAC (off=0x0005 bit1 in linux) - UNSURE per chip.
    { PWR_WRITE, REG_APS_FSMCO+1, 0x02, 0x00 },                 // UNSURE: clear off-mac
    { PWR_POLL,  REG_APS_FSMCO+1, 0x02, 0x00 },                 // wait until powered
    // 3. enable the AFE: turn on the macro-block (BIT_MAC_PWR ...).
    { PWR_WRITE, REG_SYS_CLK_CTRL, 0x08, 0x08 },                // analog clock to mac
    // 4. bring up the crystal + pll.
    { PWR_WRITE, REG_AFE_XTAL_CTRL, 0x40, 0x00 },               // gate off xtal pdn
    { PWR_DELAY_US, 0, 0, 60 },
    // 5. enable LDO + switching power supply.
    { PWR_WRITE, REG_SPS0_CTRL,   0xFF, 0x2B },                 // UNSURE: sps to active
    { PWR_DELAY_US, 0, 0, 100 },
    // 6. release the digital core: function-enable mac.
    { PWR_WRITE, REG_CR,          0x00, 0x00 },                 // settle CR
    { PWR_WRITE, REG_CR,          0xFF, 0xFF },                 // raw write of low byte
    { PWR_END,   0, 0, 0 },
};

// card-disable flow (power down) - reverse the above into deep sleep.
static const PwrStep kPwrOff[] = {
    { PWR_WRITE, REG_CR,          0xFF, 0x00 },                 // mac func off
    { PWR_WRITE, REG_SYS_FUNC_EN, FEN_CPUEN, 0x00 },           // stop the 8051
    { PWR_WRITE, REG_APS_FSMCO+1, 0x02, 0x02 },                 // request off-mac
    { PWR_WRITE, REG_RSV_CTRL,    0xFF, 0x0E },                 // re-lock power regs
    { PWR_END,   0, 0, 0 },
};

// run a power-sequence table. returns false if a POLL step times out.
static bool run_pwr_seq(const PwrStep* seq) {
    for (int i = 0; seq[i].cmd != PWR_END; i++) {
        const PwrStep& s = seq[i];
        switch (s.cmd) {
        case PWR_WRITE: {
            uint8_t cur = r8(s.off);
            cur = (uint8_t)((cur & ~s.mask) | (s.val & s.mask));
            w8(s.off, cur);
            break;
        }
        case PWR_POLL:
            if (!poll8(s.off, s.mask, s.val, 50)) {
                logx("[rtw] pwr-seq poll timeout at off=", s.off);
                return false;
            }
            break;
        case PWR_DELAY_US:
            // the pit clock is ms-resolution; every microsecond delay in these
            //  tables is sub-millisecond, so round up to a single 1ms wait.
            Timer::WaitMs(1);
            break;
        case PWR_DELAY_MS:
            Timer::WaitMs(s.val);
            break;
        default: break;
        }
    }
    return true;
}

// this initialises the link-list table. each page's next pointer goes through
// REG_LLT_INIT, and txpktbuf_bndy splits tx from rx.
#define LLT_OP_WRITE   (0x1u << 30)
#define LLT_OP_NO_ACT  (0x0u << 30)
#define LLT_POLLING    (0x3u << 30)   // busy flag in the top 2 bits

static bool llt_write(uint32_t addr, uint32_t data) {
    uint32_t v = LLT_OP_WRITE | ((addr & 0xFF) << 8) | (data & 0xFF);
    w32(REG_LLT_INIT, v);
    // poll until op-code returns to no-action (write committed).
    uint32_t start = Timer::GetTicks();
    while ((r32(REG_LLT_INIT) & (0x3u << 30)) != LLT_OP_NO_ACT) {
        if (Timer::GetTicks() - start > 20) return false;
    }
    return true;
}

static bool llt_init(uint8_t txpktbuf_bndy) {
    // total pages depends on the fifo size; 255 is the common max page index for
    //  these parts. link 0..bndy-1 as the tx free list, bndy..last as rx.
    const uint8_t last_page = 0xFF;
    for (uint32_t i = 0; i < txpktbuf_bndy - 1u; i++)
        if (!llt_write(i, i + 1)) return false;
    if (!llt_write(txpktbuf_bndy - 1u, 0xFF)) return false;       // tx list terminates
    for (uint32_t i = txpktbuf_bndy; i < last_page; i++)
        if (!llt_write(i, i + 1)) return false;
    if (!llt_write(last_page, txpktbuf_bndy)) return false;       // rx ring wraps
    return true;
}

// the dma rings need page-aligned, identity-mapped memory. PMM::AllocBytes gives
// contiguous pages where virtual equals physical.
static bool alloc_ring(RtwRing* r) {
    r->bd = (RtwBufDesc*)PMM::AllocBytes(sizeof(RtwBufDesc) * RTW_RING_SZ);
    r->buf = (uint8_t*)PMM::AllocBytes((size_t)RTW_BUF_BYTES * RTW_RING_SZ);
    if (!r->bd || !r->buf) return false;
    r->bd_phys  = KernelPhysOf(r->bd);    // AllocBytes is a direct-map pointer
    r->buf_phys = KernelPhysOf(r->buf);
    memset(r->bd, 0, sizeof(RtwBufDesc) * RTW_RING_SZ);
    memset(r->buf, 0, (size_t)RTW_BUF_BYTES * RTW_RING_SZ);
    r->host_idx = 0;
    r->hw_idx   = 0;
    // pre-point every buffer-descriptor at its payload slot.
    for (uint32_t i = 0; i < RTW_RING_SZ; i++) {
        uint64_t pa = r->buf_phys + (uint64_t)i * RTW_BUF_BYTES;
        r->bd[i].dma_low  = (uint32_t)(pa & 0xFFFFFFFFu);
        r->bd[i].dma_high = (uint32_t)(pa >> 32);
        r->bd[i].buf_size = RTW_BUF_BYTES;
        r->bd[i].info     = 0;
    }
    return true;
}

// program the ring base-address registers and reset the host and dma indices. wires
// the mgmt tx queue and the rx queue the supplicant uses; bcn/vo/vi/be/bk stay at zero
// base.
static void program_rings() {
    // rx ring base (64-bit) + capacity (low 12 bits of the idx reg = size).
    w32(REG_RX_DESA,     (uint32_t)(g_state.rx.bd_phys & 0xFFFFFFFFu));
    w32(REG_RX_DESA + 4, (uint32_t)(g_state.rx.bd_phys >> 32));
    w16(REG_RXQ_RXBD_IDX, RTW_RING_SZ);          // tell hw the ring length

    // mgmt tx ring base (64-bit).
    w32(REG_MGQ_DESA,     (uint32_t)(g_state.tx.bd_phys & 0xFFFFFFFFu));
    w32(REG_MGQ_DESA + 4, (uint32_t)(g_state.tx.bd_phys >> 32));
    w16(REG_MGQ_TXBD_IDX, 0);                     // host index starts at 0

    // hand the rx ring fully to the device: host index = last slot so the dma
    //  engine owns every descriptor.
    w16(REG_RXQ_RXBD_IDX, RTW_RING_SZ - 1);
}

// download enables the path, copies each 4kb page and releases the 8051, then
// polls for WINTINI_RDY. the 32-byte header is skipped as linux does.
#define REG_FW_START_ADDRESS  0x1000   // the 8051 firmware ram window in mmio
#define RTW_FW_HDR_SIZE       32       // realtek fw file header bytes
#define RTW_FW_PAGE_SIZE      4096     // download page granularity
#define RTW_FW_MAX            (256*1024) // generous cap; real blobs ~80-130kb

// the candidate firmware filenames per chip, tried in order under WIFI_RTW_FW_DIR.
//  rtw88 uses rtwXXXX_fw.bin; the older parts (rtlwifi) use rtlXXXXefw.bin.
static const char* fw_names(RtwChip chip, int idx) {
    switch (chip) {
    case RTW_CHIP_8821C:
        return idx==0 ? "rtw8821c_fw.bin" : idx==1 ? "rtl8821cefw.bin"
             : idx==2 ? "rtl8821cefw_29.bin" : nullptr;
    case RTW_CHIP_8822C:
        return idx==0 ? "rtw8822c_fw.bin" : idx==1 ? "rtl8822cefw.bin" : nullptr;
    case RTW_CHIP_8723B:
        return idx==0 ? "rtl8723befw.bin" : idx==1 ? "rtl8723befw_36.bin" : nullptr;
    case RTW_CHIP_8812A:
        return idx==0 ? "rtl8812aefw.bin" : idx==1 ? "rtl8812aefw_wowlan.bin" : nullptr;
    default:
        return nullptr;
    }
}

// load the blob bytes into the chip. `blob`/`len` already point past nothing - 
//  we strip the realtek header here. returns true once the on-chip cpu reports
//  init-complete.
static bool fw_download(const uint8_t* blob, int len) {
    if (len <= RTW_FW_HDR_SIZE) { log("[rtw] fw too small\r\n"); return false; }
    const uint8_t* body = blob + RTW_FW_HDR_SIZE;
    int body_len = len - RTW_FW_HDR_SIZE;

    // 1. enable the download path + select ram.
    uint32_t ctrl = r32(REG_MCUFW_CTRL);
    ctrl |= MCUFW_FWDL_EN | MCUFW_RAM_DL_SEL;
    w32(REG_MCUFW_CTRL, ctrl);
    // a tiny settle, then confirm the enable stuck.
    Timer::WaitMs(1);
    if (!(r32(REG_MCUFW_CTRL) & MCUFW_FWDL_EN)) {
        log("[rtw] fwdl enable did not latch\r\n");
        return false;
    }

    // 2. page-by-page copy into the firmware ram window. realtek selects the
    //    target 4kb page via the low bits of REG_MCUFW_CTRL (the "page select"
    //    field), then writes the page bytes into REG_FW_START_ADDRESS.
    int pages = (body_len + RTW_FW_PAGE_SIZE - 1) / RTW_FW_PAGE_SIZE;
    for (int p = 0; p < pages; p++) {
        // select page `p`: rmw the page-index byte at REG_MCUFW_CTRL+2 (BIT_ROM_PGE
        //  / page-select per rtw88 fw.c). UNSURE: the exact field shifts per chip.
        uint8_t pgsel = r8(REG_MCUFW_CTRL + 2);
        pgsel = (uint8_t)((pgsel & 0xF8) | (p & 0x07));
        w8(REG_MCUFW_CTRL + 2, pgsel);

        int off = p * RTW_FW_PAGE_SIZE;
        int chunk = body_len - off;
        if (chunk > RTW_FW_PAGE_SIZE) chunk = RTW_FW_PAGE_SIZE;
        // copy the page as dwords into the mmio fw window (the chip latches it
        //  into 8051 code ram). pad the final partial page with the tail bytes
        //  only - do not over-read the blob.
        int i = 0;
        for (; i + 4 <= chunk; i += 4) {
            uint32_t v = (uint32_t)body[off+i] | ((uint32_t)body[off+i+1] << 8) |
                         ((uint32_t)body[off+i+2] << 16) | ((uint32_t)body[off+i+3] << 24);
            w32(REG_FW_START_ADDRESS + i, v);
        }
        // trailing 1-3 bytes (last page): assemble a zero-padded dword.
        if (i < chunk) {
            uint32_t v = 0;
            for (int b = 0; i + b < chunk; b++) v |= (uint32_t)body[off+i+b] << (8*b);
            w32(REG_FW_START_ADDRESS + i, v);
        }
    }

    // 3. clear the download enable, release the 8051, wait for init-done.
    ctrl = r32(REG_MCUFW_CTRL);
    ctrl &= ~MCUFW_FWDL_EN;
    w32(REG_MCUFW_CTRL, ctrl);

    // toggle the cpu reset: clear then set FEN_CPUEN to restart the 8051 on the
    //  freshly-downloaded image.
    uint16_t fen = r16(REG_SYS_FUNC_EN);
    w16(REG_SYS_FUNC_EN, (uint16_t)(fen & ~FEN_CPUEN));
    Timer::WaitMs(1);
    w16(REG_SYS_FUNC_EN, (uint16_t)(fen | FEN_CPUEN));

    // poll the firmware-init-ready flag (WINTINI_RDY). on real silicon the 8051
    //  sets this within a few ms of a good image.
    if (!poll32(REG_MCUFW_CTRL, MCUFW_WINTINI_RDY, MCUFW_WINTINI_RDY, 200)) {
        log("[rtw] firmware init-ready not signalled (no real hw / bad blob)\r\n");
        return false;
    }
    log("[rtw] firmware init complete\r\n");
    return true;
}

// read the firmware file from the kurono fs and hand it to fw_download. tries the
//  per-chip candidate names. returns false (cleanly) if none are present - this
//  is the expected path in-tree, since the blob is not shipped.
static bool load_firmware_from_fs() {
    // a per-page scratch read buffer would be cleaner, but KVFS::ReadFile wants a
    //  single destination; allocate a dma-free heap-ish buffer from pmm (it is
    //  large, and we free it after download).
    uint8_t* buf = (uint8_t*)PMM::AllocBytes(RTW_FW_MAX);
    if (!buf) { log("[rtw] no memory for fw buffer\r\n"); return false; }

    bool ok = false;
    for (int i = 0; ; i++) {
        const char* name = fw_names(g_state.chip, i);
        if (!name) break;
        char path[160];
        int n = 0;
        const char* dir = WIFI_RTW_FW_DIR;
        for (const char* c = dir; *c && n < 150; c++) path[n++] = *c;
        for (const char* c = name; *c && n < 159; c++) path[n++] = *c;
        path[n] = 0;
        if (!KVFS::Exists(path)) continue;
        int got = KVFS::ReadFile(path, buf, RTW_FW_MAX);
        if (got <= 0) { log("[rtw] fw read failed: "); log(path); log("\r\n"); continue; }
        log("[rtw] firmware found: "); log(path); log("\r\n");
        ok = fw_download(buf, got);
        break;
    }
    if (!ok) log("[rtw] no usable firmware under " WIFI_RTW_FW_DIR "\r\n");
    PMM::FreeBytes(buf, RTW_FW_MAX);
    return ok;
}

// mac init: bring the dma + protocol engines up after power-on
//  ref: rtw88 mac.c rtw_mac_init (the post-power-on band fifo/queue setup). this
//  is the order: trxdma enable, fifo page boundary + rqpn, llt, then flip the CR
//  function-enable bits so the protocol/schedule/tx/rx engines run.
static bool mac_init() {
    // enable the dma engine + map queues to the priority pages.
    w32(REG_TRXDMA_CTRL, 0x0000F771);     // UNSURE: per-chip queue->page map

    // page-boundary between tx and rx fifo pages. 0xB0 is a common value on
    //  these parts (tx gets pages 0..0xAF, rx the rest).
    const uint8_t txpktbuf_bndy = 0xB0;
    w8(REG_TRXFF_BNDY + 1, txpktbuf_bndy);

    // reserved-queue page numbers: how many fifo pages each tx priority owns.
    //  the high byte enables "load rqpn" (BIT_LD_RQPN). UNSURE bytes per chip.
    w32(REG_RQPN, 0x80E60808);
    w8 (REG_RQPN_NPQ, 0x00);
    w16(REG_RQPN_NPQ + 1, 0x0010);

    // build the link-list table for the fifo pages.
    if (!llt_init(txpktbuf_bndy)) { log("[rtw] llt init failed\r\n"); return false; }

    // flip on the mac function-enable bits: protocol engine, scheduler, tx/rx
    //  mac, and the dma front-ends.
    uint16_t cr = (uint16_t)(CR_HCI_TXDMA_EN | CR_HCI_RXDMA_EN | CR_TXDMA_EN |
                             CR_RXDMA_EN | CR_PROTOCOL_EN | CR_SCHEDULE_EN |
                             CR_MACTXEN | CR_MACRXEN);
    w16(REG_CR, cr);
    return true;
}

// chip detect from the pci device id
static RtwChip detect_chip(uint16_t device) {
    switch (device) {
    case 0x8821: case 0xc821: case 0xc822: return RTW_CHIP_8821C;
    case 0xb822:                            return RTW_CHIP_8822C;
    case 0x8723: case 0xb723:               return RTW_CHIP_8723B;
    case 0x8812:                            return RTW_CHIP_8812A;
    default:                                return RTW_CHIP_8821C; // sane default
    }
}
static const char* chip_name(RtwChip c) {
    switch (c) {
    case RTW_CHIP_8821C: return "rtl8821ce";
    case RTW_CHIP_8822C: return "rtl8822ce";
    case RTW_CHIP_8723B: return "rtl8723be";
    case RTW_CHIP_8812A: return "rtl8812ae";
    default:             return "rtw";
    }
}

// this reads the station mac from efuse through REG_EFUSE_CTRL, using a per-chip
// address, and publishes it if the bytes look valid.
static uint8_t efuse_read_byte(uint16_t addr) {
    // REG_EFUSE_CTRL: [31]=valid/trigger, [23:16]=data, [17:8]=addr (per rtw88).
    uint32_t cmd = ((uint32_t)(addr & 0x3FF) << 8);
    w32(REG_EFUSE_CTRL, cmd);                 // addr, valid=0 -> request read
    if (!poll32(REG_EFUSE_CTRL, (1u<<31), (1u<<31), 10)) return 0xFF;  // wait valid
    return (uint8_t)((r32(REG_EFUSE_CTRL) >> 16) & 0xFF);
}
static bool read_efuse_mac(uint8_t out[6]) {
    uint16_t base;
    switch (g_state.chip) {
    case RTW_CHIP_8821C: base = 0x11A; break;
    case RTW_CHIP_8822C: base = 0x12A; break;   // UNSURE per chip
    case RTW_CHIP_8723B: base = 0x11A; break;
    case RTW_CHIP_8812A: base = 0x11A; break;
    default:             base = 0x11A; break;
    }
    uint8_t all_ff = 0xFF, all_00 = 0x00;
    for (int i = 0; i < 6; i++) {
        out[i] = efuse_read_byte((uint16_t)(base + i));
        all_ff &= out[i];
        all_00 |= out[i];
    }
    // valid iff not all-ff and not all-zero.
    return !(all_ff == 0xFF || all_00 == 0x00);
}

//  WifiRadioOps implementation

// start(): the full bring-up. power-on seq -> mac init -> dma rings -> firmware.
//  fails cleanly (returns false, leaves the radio quiesced) if the mmio window is
//  dead or the firmware is absent - no faking association without hardware.
static bool rtw_start(void* ctx) {
    RtwState* s = (RtwState*)ctx;
    if (s->started) return true;

    if (!s->mmio_ok) {
        log("[rtw] start: mmio window dead - cannot bring up\r\n");
        return false;
    }
    log("[rtw] bring-up: "); log(chip_name(s->chip)); log("\r\n");

    // runs the power-on sequence (the realtek pwr_seq).
    if (!run_pwr_seq(kPwrOn)) {
        log("[rtw] power-on sequence failed\r\n");
        return false;
    }

    // 2. allocate the dma rings before mac init wires their base regs.
    if (!s->rings_ok) {
        if (!alloc_ring(&s->tx) || !alloc_ring(&s->rx)) {
            log("[rtw] dma ring alloc failed\r\n");
            return false;
        }
        s->rings_ok = true;
    }

    // 3. mac init (trxdma, fifo pages, llt, CR function-enable).
    if (!mac_init()) return false;

    // 4. program the ring base-address regs + indices.
    program_rings();

    // 5. firmware download - required for these parts. clean fail if absent.
    if (!s->fw_loaded) {
        s->fw_loaded = load_firmware_from_fs();
        if (!s->fw_loaded) {
            log("[rtw] start aborted: firmware not loaded\r\n");
            // leave the mac powered but un-started; stop() can power it down.
            return false;
        }
    }

    // 6. baseline receive config: accept my-mac + broadcast + (bssid-checked)
    //    beacons, and append the phy-status so get_signal has rssi.
    uint32_t rcr = RCR_APM | RCR_AB | RCR_AM | RCR_CBSSID_BCN | RCR_APP_PHYST_RXFF;
    w32(REG_RCR, rcr);
    // open the rx filter maps so mgmt (beacon/probe-resp/auth/assoc) + data reach
    //  us; the 802.11 stack does the fine filtering.
    w16(REG_RXFLTMAP0, 0xFFFF);   // all mgmt subtypes
    w16(REG_RXFLTMAP1, 0x0000);   // no bare ctrl frames
    w16(REG_RXFLTMAP2, 0xFFFF);   // all data subtypes

    // adopt the efuse mac if the chip has one (informational; the stack already
    //  derived a station mac at RegisterRadio time).
    uint8_t mac[6];
    if (read_efuse_mac(mac)) {
        for (int i = 0; i < 6; i++) w8(REG_MACID + i, mac[i]);
        log("[rtw] efuse mac programmed\r\n");
    }

    // unmask the rx + tx-ok interrupts (we still poll, but enabling them lets a
    //  future irq path drain via DeliverRx).
    w32(REG_HIMR0, 0xFFFFFFFFu);

    s->started = true;
    s->last_rssi = -90;
    log("[rtw] radio started\r\n");
    return true;
}

static void rtw_stop(void* ctx) {
    RtwState* s = (RtwState*)ctx;
    if (!s->mmio_ok) { s->started = false; return; }
    // mask interrupts, idle the mac, then run the power-down sequence.
    w32(REG_HIMR0, 0x00000000u);
    w16(REG_CR, 0x0000);
    run_pwr_seq(kPwrOff);
    s->started = false;
    log("[rtw] radio stopped\r\n");
}

// this tunes the rf synth and also sends the h2c set-channel if firmware is up. a
// short settle keeps the scan dwell from racing.
static bool h2c_cmd(uint8_t id, const uint8_t* p, int n); // fwd

static bool rtw_set_channel(void* ctx, int ch) {
    RtwState* s = (RtwState*)ctx;
    if (!s->mmio_ok) return false;
    if (ch < 1 || ch > 196) return false;

    // 2.4ghz vs 5ghz bb path marker.
    bool is_2g = (ch <= 14);
    w8(REG_CCK_CHECK, is_2g ? 0x00 : 0x80);   // bit7 set => 5ghz-only

    // direct rf channel write (older parts / always-safe). the rf reg-write port
    //  on these chips is the LSSI write at REG 0x18 of path-A; we model it as a
    //  word write of the channel into the rf-channel reg shadow. UNSURE: the full
    //  rf serial-bus write needs the per-chip phy tables on real hw.
    w32(REG_FPGA0_RFMOD, (r32(REG_FPGA0_RFMOD) & ~0x300) | (is_2g ? 0x000 : 0x100));

    // firmware h2c set-channel (rtw88 path). best-effort; ignored if fw absent.
    if (s->fw_loaded) {
        uint8_t pl[3] = { (uint8_t)ch, (uint8_t)(is_2g ? 0 : 1), 0 };
        h2c_cmd(H2C_SET_CHANNEL, pl, 3);
    }

    s->channel = ch;
    Timer::WaitMs(10);   // synth settle
    return true;
}

// config_bss(): program the bssid regs + enable bssid-checked rx so only the
//  joined bss reaches us.
//  ref: rtw88 mac.c / rtlwifi set_hw_reg(HW_VAR_BSSID).
static bool rtw_config_bss(void* ctx, const uint8_t bssid[6], const char* ssid) {
    RtwState* s = (RtwState*)ctx;
    if (!s->mmio_ok) return false;
    for (int i = 0; i < 6; i++) { s->bssid[i] = bssid[i]; w8(REG_BSSID + i, bssid[i]); }
    int i = 0; if (ssid) { for (; ssid[i] && i < 32; i++) s->ssid[i] = ssid[i]; } s->ssid[i] = 0;

    // turn on bssid checking for data + beacon now that the bssid is set.
    uint32_t rcr = r32(REG_RCR) | RCR_CBSSID_DATA | RCR_CBSSID_BCN;
    w32(REG_RCR, rcr);

    // notify firmware we are joining (media-status connect). best-effort.
    if (s->fw_loaded) {
        uint8_t pl[3] = { 1 /*connect*/, 0, 0 };
        h2c_cmd(H2C_MEDIA_STATUS, pl, 3);
    }
    return true;
}

// set_key(): do not offload crypto, so return false and let the 802.11 stack do ccmp
// in software, which it is designed to fall back to. the cam key table in rtw88 sec.c
// is not wired here.
static bool rtw_set_key(void* ctx, int idx, const uint8_t* key, int key_len, int type) {
    (void)ctx; (void)idx; (void)key; (void)key_len; (void)type;
    return false;   // software ccmp
}

// this enqueues a frame on the management ring with its 48-byte descriptor in front.
static bool rtw_tx_frame(void* ctx, const uint8_t* frame, int len) {
    RtwState* s = (RtwState*)ctx;
    if (!s->mmio_ok || !s->rings_ok) return false;
    if (len <= 0 || len > (RTW_BUF_BYTES - RTW_TXDESC_BYTES)) return false;

    uint32_t slot = s->tx.host_idx % RTW_RING_SZ;
    uint8_t* buf = s->tx.buf + (uint64_t)slot * RTW_BUF_BYTES;

    // build the tx descriptor header in the slot, then the frame after it.
    RtwTxDesc* d = (RtwTxDesc*)buf;
    memset(d, 0, sizeof(*d));
    // dw0: [15:0] pkt size = frame len; [23:16] desc size (offset to mac hdr);
    //      [31] OWN = hand to hardware. (ref: rtw88 txdesc GET/SET_TX_DESC_*)
    d->dw[0] = ((uint32_t)len & 0xFFFF) |
               (((uint32_t)RTW_TXDESC_BYTES & 0xFF) << 16) |
               (1u << 31);
    // dw1: QSEL - mgmt queue select (0x12 = mgmt high). UNSURE: qsel codes per
    //      chip; 0x12 is the common mgmt value in rtlwifi. mac-id 0.
    d->dw[1] = (0x12u << 8);
    // dw3: sequence - let hardware assign (HWSEQ_EN) by leaving the seq field 0
    //      and setting the hw-seq enable hint.
    d->dw[3] = 0;
    // dw4:
    d->dw[4] = 0;

    // copy the 802.11 frame right after the descriptor.
    memcpy(buf + RTW_TXDESC_BYTES, frame, len);

    // point this slot's buffer-descriptor at {desc+frame} and mark first+last
    //  segment + own.
    uint64_t pa = s->tx.buf_phys + (uint64_t)slot * RTW_BUF_BYTES;
    s->tx.bd[slot].dma_low  = (uint32_t)(pa & 0xFFFFFFFFu);
    s->tx.bd[slot].dma_high = (uint32_t)(pa >> 32);
    s->tx.bd[slot].buf_size = (uint16_t)(RTW_TXDESC_BYTES + len);
    s->tx.bd[slot].info     = 0xC000;   // FS|LS (first+last segment)

    // this advances the host index, with a barrier keeping the descriptor and frame stores before it.
    __asm__ __volatile__("" ::: "memory");
    s->tx.host_idx = (s->tx.host_idx + 1) % RTW_RING_SZ;
    w16(REG_MGQ_TXBD_IDX, (uint16_t)s->tx.host_idx);
    return true;
}

// this drains one rx frame when the hardware has filled a descriptor, parses
// length and phy status and copies it without its fcs.
static bool rxdesc_owned_by_host(const uint8_t* desc) {
    // rx desc dw0 bit31 OWN: 0 => hardware has written it (host may read). some
    //  parts invert this; we treat OWN==0 as "ready for host". UNSURE per chip.
    uint32_t dw0 = (uint32_t)desc[0] | ((uint32_t)desc[1]<<8) |
                   ((uint32_t)desc[2]<<16) | ((uint32_t)desc[3]<<24);
    return (dw0 & (1u<<31)) == 0;
}

static int rtw_rx_poll(void* ctx, uint8_t* out, int out_max) {
    RtwState* s = (RtwState*)ctx;
    if (!s->mmio_ok || !s->rings_ok) return 0;

    uint32_t slot = s->rx.host_idx % RTW_RING_SZ;
    uint8_t* buf = s->rx.buf + (uint64_t)slot * RTW_BUF_BYTES;

    if (!rxdesc_owned_by_host(buf)) return 0;   // hardware hasn't filled it

    // rx desc dw0: [13:0] pkt length; [30:24] drvinfo size (in 8-byte units);
    //  the mpdu starts after the 24-byte desc + drvinfo. (ref: rtw88 rx.c)
    uint32_t dw0 = (uint32_t)buf[0] | ((uint32_t)buf[1]<<8) |
                   ((uint32_t)buf[2]<<16) | ((uint32_t)buf[3]<<24);
    int pkt_len  = (int)(dw0 & 0x3FFF);
    int drvinfo  = (int)((dw0 >> 24) & 0x7F) * 8;
    int hdr_off  = RTW_RXDESC_BYTES + drvinfo;

    // recover rssi from the phy-status (drvinfo). the layout is per-chip; the
    //  first phy-status byte's pwdb (0..100) maps to dBm ~ pwdb-100. UNSURE: real
    //  parts need the per-chip pwdb->dBm curve.
    if (drvinfo >= 4 && hdr_off <= RTW_BUF_BYTES) {
        uint8_t pwdb = buf[RTW_RXDESC_BYTES + 0];
        int dbm = (int)pwdb - 100;
        if (dbm < -100) dbm = -100;
        if (dbm > 0)    dbm = 0;
        s->last_rssi = dbm;
    }

    int copy = pkt_len;
    if (hdr_off + copy > RTW_BUF_BYTES) copy = RTW_BUF_BYTES - hdr_off;
    if (copy < 0) copy = 0;
    if (copy > out_max) copy = out_max;
    // strip the trailing 4-byte fcs if the hardware kept it (we did not set
    //  RCR_APP_FCS, so normally it is already stripped; guard anyway).
    if (copy >= 4 && (r32(REG_RCR) & RCR_APP_FCS)) copy -= 4;
    if (copy > 0) memcpy(out, buf + hdr_off, copy);

    // hand the slot back to the hardware: set OWN, advance the index. the OWN re-arm is a
    // plain store and the index write below is volatile; a compiler barrier keeps the OWN
    // store from sinking past the index bump so the engine never sees it host-owned.
    buf[3] |= 0x80;   // re-arm OWN
    __asm__ __volatile__("" ::: "memory");
    s->rx.host_idx = (s->rx.host_idx + 1) % RTW_RING_SZ;
    w16(REG_RXQ_RXBD_IDX, (uint16_t)((s->rx.host_idx + RTW_RING_SZ - 1) % RTW_RING_SZ));
    return copy;
}

static int rtw_get_signal(void* ctx) {
    RtwState* s = (RtwState*)ctx;
    return s->last_rssi;
}

// load_firmware(): the stack-driven entry point. our firmware comes from the fs
//  (the stack does not ship it), so a caller-provided blob is taken verbatim if
//  non-null, else we read from the fs.
static bool rtw_load_firmware(void* ctx, const uint8_t* blob, int len) {
    RtwState* s = (RtwState*)ctx;
    if (!s->mmio_ok) return false;
    if (blob && len > 0) { s->fw_loaded = fw_download(blob, len); return s->fw_loaded; }
    s->fw_loaded = load_firmware_from_fs();
    return s->fw_loaded;
}

// h2c (host-to-cpu) command mailbox
//  ref: rtw88 fw.c rtw_fw_send_h2c_command. up to 4 payload bytes go in the
//  HMEBOX registers; the high bytes + "fire" trigger go in the metadata reg.
//  used by set_channel / config_bss above. best-effort: if the box is busy we
//  drop the command (a scan/connect retry re-issues it).
static bool h2c_cmd(uint8_t id, const uint8_t* p, int n) {
    if (!g_state.fw_loaded || n > 7) return false;
    // pack up to 4 bytes into HMEBOX_0 (low box) and the rest into the ext box;
    //  here we keep it to the low box (<=3 payload bytes covers our commands).
    uint32_t box = id;
    for (int i = 0; i < n && i < 3; i++) box |= (uint32_t)p[i] << (8 * (i + 1));
    w32(REG_HMEBOX_0, box);
    // fire: set the trigger bit for box 0 in the metadata reg. UNSURE: the exact
    //  trigger encoding differs per chip fw.
    w8(REG_HMETFR, (uint8_t)(r8(REG_HMETFR) | 0x01));
    return true;
}

//  registration
bool Registered() { return g_registered; }

bool TryRegister() {
    if (g_registered) return true;

    // probe the pci bus (idempotent) and bail unless it is a realtek rtw part.
    if (!WifiDev::Present()) return false;
    const WifiDevice* d = WifiDev::Info();
    if (!d || d->family != WIFI_FAM_REALTEK_RTW) return false;

    // populate our private state.
    g_state = RtwState{};
    g_state.dev     = d;
    g_state.chip    = detect_chip(d->device);
    g_state.mmio_ok = d->mmio_mapped;
    g_state.channel = 1;
    g_state.last_rssi = -100;

    log("[rtw] detected "); log(chip_name(g_state.chip));
    log(g_state.mmio_ok ? " (mmio live)\r\n" : " (mmio DEAD - bring-up will fail)\r\n");

    // fill the ops vtable.
    g_ops.start         = rtw_start;
    g_ops.stop          = rtw_stop;
    g_ops.set_channel   = rtw_set_channel;
    g_ops.config_bss    = rtw_config_bss;
    g_ops.set_key       = rtw_set_key;
    g_ops.tx_frame      = rtw_tx_frame;
    g_ops.rx_poll       = rtw_rx_poll;
    g_ops.get_signal    = rtw_get_signal;
    g_ops.load_firmware = rtw_load_firmware;

    // register with the 802.11 stack. it will call start() at the first scan/
    //  connect.
    Ieee80211::RegisterRadio(&g_ops, &g_state, (WifiDevice*)d);
    g_registered = true;
    log("[rtw] registered realtek radio with the 802.11 stack\r\n");
    return true;
}

} // namespace WifiRtw
// end of file.
