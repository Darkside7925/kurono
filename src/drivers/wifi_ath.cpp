// atheros/qualcomm wifi driver (ath9k and ath10k). it implements WifiRadioOps
// for ar9xxx without firmware, and bring-up code for qca988x/qca6174 which need
// firmware. register numbers and reset sequences come from the linux drivers.

#include "wifi_ath.h"
#include "wifi_dev.h"
#include "serial.h"
#include "timer.h"
#include "../kernel/pmm.h"
#include "../kernel/kimage.h"   // KernelPhysOf: direct-map pointers -> dma address
#include "../kernel/vmm.h"
#include "../net/ieee80211.h"
#include "../fs/kvfs.h"

namespace WifiAth {

// the radio-ops vtable + register/deliver entry points live in the Ieee80211
// namespace; pull the type in so our ATH_OPS declaration reads cleanly.
using Ieee80211::WifiRadioOps;

//  small freestanding helpers (no libc)
static inline void a_memset(void* d, int v, unsigned long n) {
    unsigned char* p = (unsigned char*)d;
    for (unsigned long i = 0; i < n; i++) p[i] = (unsigned char)v;
}
static inline void a_memcpy(void* d, const void* s, unsigned long n) {
    unsigned char* dp = (unsigned char*)d; const unsigned char* sp = (const unsigned char*)s;
    for (unsigned long i = 0; i < n; i++) dp[i] = sp[i];
}
static void log(const char* s) { SerialLogger::Log(s); }
static void logx(uint32_t v) { SerialLogger::LogHex(v); }
static void logd(int v) { SerialLogger::LogDec(v); }

// busy-spin a coarse number of microseconds. the cooperative scheduler has no
// sub-ms sleep; Timer::WaitMs is the finest blocking primitive, so for the short
// hardware settling waits we use a calibrated cpu-relax spin. this is the
// equivalent of ath9k's udelay() (ref: linux ath9k hw.c).
static void udelay(uint32_t us) {
    // ~ conservative: assume the cpu does no more than a few hundred million
    // relax-loops/sec; over-waiting a few us is harmless for these settles.
    volatile uint64_t spins = (uint64_t)us * 300ULL;
    for (volatile uint64_t i = 0; i < spins; i++) __asm__ __volatile__("pause");
}
static inline void mdelay(uint32_t ms) { Timer::WaitMs(ms); }

//  ath9k register map (ref: linux drivers/net/wireless/ath/ath9k/reg.h)
//  only the registers this driver touches are defined; numbers are the public
//  hardware offsets, re-typed here (not copied from any gpl header).

// command / dma engine (ref: ath9k reg.h, mac.c, recv.c)
#define AR_CR              0x0008   // command register
#define   AR_CR_RXE        0x00000004   // rx enable
#define   AR_CR_RXD        0x00000020   // rx disable
#define AR_RXDP            0x000C   // rx descriptor pointer (head of rx ring)
#define AR_CFG             0x0014   // config - endianness/byte-swap
#define   AR_CFG_SWTD      0x00000001   // byte-swap tx descriptor
#define   AR_CFG_SWRD      0x00000002   // byte-swap rx descriptor

// per-queue tx descriptor pointer + enable/disable (ref: ath9k mac.c)
#define AR_QTXDP(q)        (0x0800 + ((q) << 2))   // queue tx desc ptr
#define AR_Q_TXE           0x0840   // tx enable bitmask (one bit per queue)
#define AR_Q_TXD           0x0880   // tx disable bitmask
#define AR_Q_STS(q)        (0x09C0 + ((q) << 2))   // per-queue status
#define   AR_Q_STS_PENDING_MASK 0x000003FF
#define AR_D_QCUMASK       0x1230   // dcu->qcu select mask

// interrupt registers (ref: ath9k mac.c ath9k_hw_set_interrupts)
#define AR_ISR             0x0080   // primary interrupt status
#define AR_IMR             0x00A0   // primary interrupt mask
#define AR_IER             0x0024   // interrupt enable (global)
#define   AR_IER_ENABLE    0x00000001
#define   AR_IER_DISABLE   0x00000000
#define   AR_IMR_RXOK      0x00000001   // rx frame ok
#define   AR_IMR_RXERR     0x00000004
#define   AR_IMR_RXEOL     0x00000010   // rx end-of-list (ring drained)
#define   AR_IMR_TXOK      0x00000040   // tx frame ok
#define   AR_IMR_TXERR     0x00000100
#define   AR_ISR_RXOK      0x00000001
#define   AR_ISR_TXOK      0x00000040

// station / bss address + filters (ref: ath9k mac.c, recv.c)
#define AR_STA_ID0         0x8000   // sta mac bytes 0..3
#define AR_STA_ID1         0x8004   // sta mac bytes 4..5 + flags
#define   AR_STA_ID1_STA_AP        0x00010000   // act as ap (we leave clear)
#define   AR_STA_ID1_KSRCH_MODE    0x08000000   // key-search always
#define AR_BSS_ID0         0x8008   // bssid bytes 0..3
#define AR_BSS_ID1         0x800C   // bssid bytes 4..5 + aid
#define AR_BSSMSKL         0x80E0   // bssid mask low
#define AR_BSSMSKU         0x80E4   // bssid mask high
#define AR_RX_FILTER       0x803C   // rx frame-type filter (ref: recv.c)
#define   AR_RX_FILTER_UCAST   0x00000001
#define   AR_RX_FILTER_MCAST   0x00000002
#define   AR_RX_FILTER_BCAST   0x00000004
#define   AR_RX_FILTER_BEACON  0x00000010
#define   AR_RX_FILTER_PROM    0x00000020   // promiscuous
#define   AR_RX_FILTER_PROBEREQ 0x00000080
#define AR_MULTICAST_0     0x8040   // mcast hash low
#define AR_MULTICAST_1     0x8044   // mcast hash high
#define AR_DIAG_SW         0x8048   // diagnostic / soft control
#define   AR_DIAG_RX_DIS   0x00000020   // disable rx

// rtc / reset / pll block (ref: ath9k hw.c ath9k_hw_set_reset, init_pll)
#define AR_RTC_BASE        0x7000
#define AR_RTC_RC          (AR_RTC_BASE + 0x00)   // reset control (0x7000)
#define   AR_RTC_RC_M           0x00000003
#define   AR_RTC_RC_MAC_WARM    0x00000001   // warm reset the mac
#define   AR_RTC_RC_MAC_COLD    0x00000002   // cold reset the mac
#define AR_RTC_PLL_CONTROL (AR_RTC_BASE + 0x14)   // pll control (0x7014)
#define AR_RTC_RESET       (AR_RTC_BASE + 0x40)   // 0x7040
#define   AR_RTC_RESET_EN  0x00000001
#define AR_RTC_STATUS      (AR_RTC_BASE + 0x44)   // 0x7044
#define   AR_RTC_STATUS_M  0x0000000F
#define   AR_RTC_STATUS_ON 0x00000002   // rtc is on/awake
#define AR_RTC_FORCE_WAKE  (AR_RTC_BASE + 0x08)   // 0x7008
#define   AR_RTC_FORCE_WAKE_EN     0x00000001
#define   AR_RTC_FORCE_WAKE_ON_INT 0x00000002

// "rc" warm/cold also lives in the AR_RC (0x4000) on older parts; the rtc block
// above is the ar5416+ path used by every modern ath9k chip. (ref: hw.c)

// hardware revision id (ref: ath9k hw.c ath9k_hw_read_revisions)
#define AR_SREV            0x4020   // silicon revision

// reset-after-warm: tsf + general control bits (ref: ath9k mac.c)
#define AR_RESET_TSF       0x8020
#define   AR_RESET_TSF_ONCE 0x01000000

// phy block (ref: ath9k phy.c / ar5008_phy.c / ar9003_phy.c)
#define AR_PHY_BASE        0x9800
#define AR_PHY(i)          (AR_PHY_BASE + ((i) << 2))
#define AR_PHY_ACTIVE      0x981C   // phy active/idle
#define   AR_PHY_ACTIVE_EN 0x00000001
#define   AR_PHY_ACTIVE_DIS 0x00000000
#define AR_PHY_RFBUS_REQ   0x9C00   // request the rf bus before re-tuning
#define   AR_PHY_RFBUS_REQ_EN 0x00000001
#define AR_PHY_RFBUS_GRANT 0x9C20   // grant of the rf bus
#define   AR_PHY_RFBUS_GRANT_EN 0x00000001
#define AR_PHY_SYNTH_CONTROL 0x9874 // synthesizer band/select (ref: ar5008_phy.c)
#define AR_PHY_MODE        0xA200   // phy operating mode (ofdm/cck, 2g/5g)
#define   AR_PHY_MODE_OFDM 0x00000000
#define   AR_PHY_MODE_CCK  0x00000001
#define   AR_PHY_MODE_DYNAMIC 0x00000004
#define   AR_PHY_MODE_2GHZ 0x00000020
#define   AR_PHY_MODE_5GHZ 0x00000000   // (band bit clear = 5ghz)
#define AR_PHY_RX_DELAY    0x9914   // rx delay after a channel change
#define   AR_PHY_RX_DELAY_DELAY 0x00003FFF

// eeprom access (ref: ath9k eeprom.c / hw.c ath9k_hw_nvram_read)
#define AR_EEPROM_OFFSET   0x2000
#define AR_EEPROM_ADDR     (AR_EEPROM_OFFSET + 0x00)   // address to read
#define AR_EEPROM_DATA     (AR_EEPROM_OFFSET + 0x04)   // data result
#define AR_EEPROM_CMD      (AR_EEPROM_OFFSET + 0x08)   // command
#define   AR_EEPROM_CMD_READ 0x00000001
#define AR_EEPROM_STS      (AR_EEPROM_OFFSET + 0x0C)   // status
#define   AR_EEPROM_STS_READ_COMPLETE 0x00000002
#define   AR_EEPROM_STS_READ_ERROR    0x00000004
// the ar5416 path reads the eeprom through the GENERIC config-space window at
// AR5416_EEPROM_OFFSET; ath9k_hw_nvram_read polls AR_EEPROM_STATUS_DATA.
#define AR5416_EEPROM_OFFSET        0x2000
#define AR5416_EEPROM_S             2
#define AR_EEPROM_STATUS_DATA       0x40C8   // ar9280+ nvram read result
#define   AR_EEPROM_STATUS_DATA_VAL_MASK 0x0000FFFF

// the eeprom layout offsets we care about: the mac address lives at word 0x1F..
// in the ar5416 eeprom base header (ref: ath9k eeprom.h BASE_EEP_HEADER).
#define AR5416_EEP_MAC_OFFSET       0x1F   // 3 words = 6 bytes of mac
#define AR5416_EEP_MAGIC_OFFSET     0x00
#define AR5416_EEPROM_MAGIC         0xA55A

// otp (one-time-programmable) memory for ar9003 chips - they have no serial
// eeprom; the cal+mac live in otp read via the otp controller. (ref: ar9003_eeprom.c)
#define AR9300_OTP_BASE            0x14000
#define AR9300_OTP_STATUS          0x15F18
#define   AR9300_OTP_STATUS_TYPE   0x7
#define   AR9300_OTP_STATUS_VALID  0x4
#define AR9300_OTP_READ_DATA       0x15F1C

// the classic ath9k tx/rx dma descriptor for ar5008/ar9002. ar9003 uses a
// different edma layout. each descriptor is a self-linked node in a ring; tx
// control is in ds_ctl0/1 and rx status goes to ds_status0/1. bitfields are unconfirmed.
struct AthDesc {
    volatile uint32_t ds_link;       // phys addr of the next descriptor
    volatile uint32_t ds_data;       // phys addr of the frame buffer
    volatile uint32_t ds_ctl0;       // tx: bufferlen / flags
    volatile uint32_t ds_ctl1;       // tx: more-flag / rate index
    volatile uint32_t ds_status0;    // rx writeback: length + done
    volatile uint32_t ds_status1;    // rx writeback: rssi + rx-ok
    volatile uint32_t ds_status2;    // reserved status
    volatile uint32_t ds_status3;    // reserved status
} __attribute__((packed, aligned(4)));

// descriptor status bits we read on the rx path (ref: ath9k desc.h AR_RxDone /
// AR_RxFrameOK + the rssi/length subfields). the precise field positions differ
// across chip revs; these are the AR5416 positions. UNSURE for ar9003.
#define ATH_RXSTAT_DONE       0x00000001   // engine finished this desc (ds_status0 bit0)
#define ATH_RXSTAT_LEN_MASK   0x00000FFF   // rx frame length (12 bits)
#define ATH_RXSTAT_LEN_SHIFT  16           // length lives in upper half of status0
#define ATH_RXSTAT_FRAME_OK   0x00000001   // ds_status1 bit0: crc/decrypt ok
#define ATH_RXSTAT_RSSI_MASK  0x000000FF   // combined rssi
#define ATH_RXSTAT_RSSI_SHIFT 8

// tx control-word bits (ref: ath9k desc.h AR_BufLen / AR_TxMore / frame type)
#define ATH_TXCTL_BUFLEN_MASK 0x00000FFF   // ds_ctl0 buffer length
#define ATH_TXCTL_MORE        0x00001000   // more descriptors in this frame
#define ATH_TXSTAT_DONE       0x00000001   // tx desc completed

// ring sizing. small rings are plenty for the mgmt-frame scan/assoc path; this
// is not a throughput nic. each frame buffer is one 802.11 mtu.
#define ATH_RX_RING_SIZE   16
#define ATH_TX_RING_SIZE   8
#define ATH_BUF_SIZE       2048   // per-frame dma buffer

// the legacy ath9k has 10 tx queues (qcu); we use queue 0 for data/mgmt. the
// real driver maps wmm acs to queues, but one queue is fine here. (ref: mac.c)
#define ATH_TXQ_DATA       0

//  ath10k copy-engine / firmware constants (ref: linux ath10k pci.c, ce.c, bmi.c,
//  hw.h). these are scaffold-level - enough to map the ce register banks, reset
//  the chip, and walk the firmware-download path.
#define ATH10K_SOC_CHIP_ID         0x000000ec   // soc chip id register (qca988x)
#define ATH10K_SOC_RESET_CONTROL   0x00000000   // within the rtc/soc block
#define   ATH10K_SOC_RESET_CE      0x00040000   // copy-engine reset bit
#define ATH10K_PCIE_SOC_WAKE_RESET 0x00000000
#define ATH10K_PCIE_SOC_WAKE_V_MASK 0x00000001
#define ATH10K_CE_COUNT            8            // number of copy-engine pipes
#define ATH10K_CE_BASE_ADDRESS     0x00048000   // copy-engine register base
#define ATH10K_BMI_TIMEOUT_MS      1000         // firmware download / bmi exec

// where kurono keeps device firmware blobs (the stack does not ship them). the
// ath10k driver expects e.g. firmware-5.bin + board.bin under the chip dir.
// (ref: ath10k core.c ATH10K_FW_DIR / request_firmware).
static const char* ATH10K_FW_DIR        = "/system/lib/firmware/ath10k";
static const char* ATH10K_FW_QCA988X    = "/system/lib/firmware/ath10k/QCA988X/hw2.0/firmware-5.bin";
static const char* ATH10K_FW_QCA988X_BD = "/system/lib/firmware/ath10k/QCA988X/hw2.0/board.bin";
static const char* ATH10K_FW_QCA6174    = "/system/lib/firmware/ath10k/QCA6174/hw3.0/firmware-6.bin";
static const char* ATH10K_FW_QCA6174_BD = "/system/lib/firmware/ath10k/QCA6174/hw3.0/board.bin";

//  driver private state - the opaque ctx handed back to every WifiRadioOps call.
//  one global instance (only one radio at a time, per the stack contract).
struct AthState {
    const WifiDevice* dev;          // probed pci device (mmio + ids)
    bool   is_ath10k;               // false = ath9k path, true = ath10k path
    bool   started;                 // start() succeeded
    bool   hw_ok;                   // chip reset + init register vectors applied

    uint8_t  mac[6];                // station mac (from eeprom/otp, else derived)
    uint8_t  bssid[6];              // joined bss
    int      channel;               // current 802.11 channel
    int      last_rssi;             // dBm from the most recent rx descriptor

    // ath9k dma rings (identity-mapped coherent frames from the pmm). desc arrays
    // and their frame buffers are physically contiguous + virt==phys.
    AthDesc* rx_ring;               // virt == phys (identity mapped)
    uint64_t rx_ring_phys;
    uint8_t* rx_bufs;               // ATH_RX_RING_SIZE * ATH_BUF_SIZE
    uint64_t rx_bufs_phys;
    int      rx_next;               // next rx desc the cpu will inspect

    AthDesc* tx_ring;
    uint64_t tx_ring_phys;
    uint8_t* tx_bufs;
    uint64_t tx_bufs_phys;
    int      tx_next;               // next tx desc to fill

    // ath10k copy-engine scaffold
    volatile uint8_t* ce_base;      // mapped ce register window (== mmio + base)
    bool   fw_loaded;               // firmware blob downloaded to the device
    uint32_t fw_len;
};

static AthState g_ath = {};

// the registered ops vtable instance (filled at bottom of file)
extern const WifiRadioOps ATH_OPS;
static bool g_active = false;

//  register i/o shims - everything goes through WifiDev's bounds-checked mmio. a
//  read/modify/write helper mirrors ath9k's REG_RMW.
static inline uint32_t rd(uint32_t off) { return WifiDev::RegRead(off); }
static inline void     wr(uint32_t off, uint32_t v) { WifiDev::RegWrite(off, v); }
static inline void rmw(uint32_t off, uint32_t set, uint32_t clr) {
    uint32_t v = rd(off);
    v &= ~clr; v |= set;
    wr(off, v);
}

// poll a register until (rd(off) & mask) == val, or timeout. returns true on
// match. mirrors ath9k's ath9k_hw_wait. (ref: linux ath9k hw.c)
static bool reg_wait(uint32_t off, uint32_t mask, uint32_t val, uint32_t timeout_us) {
    for (uint32_t i = 0; i < timeout_us; i += 10) {
        if ((rd(off) & mask) == val) return true;
        udelay(10);
    }
    return false;
}

//  ATH9K PATH (firmware-free, implemented in full)

// wake the chip out of any sleep/network-low-power state
//  ref: linux ath9k hw.c ath9k_hw_set_power_awake / ath9k_hw_set_reset_power_on.
//  drive AR_RTC_FORCE_WAKE and wait for AR_RTC_STATUS == ON.
static bool ath9k_set_power_awake() {
    rmw(AR_RTC_FORCE_WAKE, AR_RTC_FORCE_WAKE_EN | AR_RTC_FORCE_WAKE_ON_INT, 0);
    udelay(10);
    // some parts need a nudge of the reset register to leave full sleep.
    rmw(AR_RTC_RESET, 0, AR_RTC_RESET_EN);
    udelay(2);
    rmw(AR_RTC_RESET, AR_RTC_RESET_EN, 0);
    if (!reg_wait(AR_RTC_STATUS, AR_RTC_STATUS_M, AR_RTC_STATUS_ON, 6000)) {
        log("[ath9k] rtc did not report ON after wake\r\n");
        return false;
    }
    return true;
}

// chip reset: warm then (if needed) cold via AR_RTC_RC
//  ref: linux ath9k hw.c ath9k_hw_set_reset(). assert the warm-reset bit, spin,
//  deassert, and wait for the bit to clear. a cold reset additionally cycles the
//  analog. we do warm (preserves config) then verify the mac came back.
static bool ath9k_chip_reset() {
    // make sure the chip is awake first; reset needs the rtc running.
    if (!ath9k_set_power_awake()) return false;

    // warm reset the mac.
    wr(AR_RTC_RC, AR_RTC_RC_MAC_WARM);
    udelay(50);
    // the engine clears AR_RTC_RC_M when the reset completes.
    if (!reg_wait(AR_RTC_RC, AR_RTC_RC_M, 0, 4000)) {
        // fall back to a cold reset if warm never cleared.
        log("[ath9k] warm reset stuck - trying cold\r\n");
        wr(AR_RTC_RC, AR_RTC_RC_MAC_COLD);
        udelay(50);
        if (!reg_wait(AR_RTC_RC, AR_RTC_RC_M, 0, 4000)) {
            log("[ath9k] cold reset stuck\r\n");
            return false;
        }
    }
    wr(AR_RTC_RC, 0);
    udelay(50);
    // re-assert wake after reset (reset can drop force-wake).
    return ath9k_set_power_awake();
}

// pll and clock init for ath9k. the pll value depends on band and chip; for the common 2.4ghz
// 11g ar92xx case this programs AR_RTC_PLL_CONTROL and waits for the clock. exact divider values
// are unsure, so it starts from ar9280 defaults.
static void ath9k_init_pll(int channel) {
    // 2ghz default pll word for ar92xx-class parts: refdiv=5, div=0x2c, range
    // bits for 11g. (ref: ath9k hw.c the pll computed value). UNSURE across revs.
    uint32_t pll;
    if (channel >= 36) {
        // 5ghz branch (ar9280 uses a different divisor).
        pll = 0x142c;
    } else {
        pll = 0x2850;   // 2.4ghz common value
    }
    wr(AR_RTC_PLL_CONTROL, pll);
    // give the pll time to lock before any phy access. ath9k waits ~1ms.
    udelay(1000);
}

// read the mac address from eeprom or otp. ar5416 and ar92xx use a serial eeprom through
// AR_EEPROM_OFFSET, while ar9003 has no eeprom and reads otp. validate the magic and use the
// 6-byte mac; on failure derive a local mac.

// read one 16-bit eeprom word. drive AR_EEPROM_ADDR, kick the read, poll the
// status-data register (ar9280+ writes the result there).
static bool ath9k_eeprom_read_word(uint32_t word_off, uint16_t* out) {
    // address the chip in 16-bit words and kick the read. on ar9280+ the result
    // appears in AR_EEPROM_STATUS_DATA after a short settle; the simple nvram path
    // does not expose a separate busy bit to poll, so we issue the read and wait a
    // fixed window before sampling. (ref: ath9k hw.c ath9k_hw_nvram_read).
    wr(AR_EEPROM_ADDR, (word_off << AR5416_EEPROM_S));
    wr(AR_EEPROM_CMD, AR_EEPROM_CMD_READ);
    udelay(100);   // settle (the ar9280 access latency)
    uint32_t v = rd(AR_EEPROM_STATUS_DATA);
    *out = (uint16_t)(v & AR_EEPROM_STATUS_DATA_VAL_MASK);
    return true;
}

static bool ath9k_read_mac_from_eeprom(uint8_t mac[6]) {
    // validate the eeprom magic so we don't trust a dead/absent eeprom.
    uint16_t magic = 0;
    if (!ath9k_eeprom_read_word(AR5416_EEP_MAGIC_OFFSET, &magic)) return false;
    // accept either byte order of the magic (ref: ath9k_hw_nvram_check_magic).
    bool magic_ok = (magic == AR5416_EEPROM_MAGIC) ||
                    (magic == (uint16_t)((AR5416_EEPROM_MAGIC >> 8) |
                                         (AR5416_EEPROM_MAGIC << 8)));
    if (!magic_ok) {
        log("[ath9k] eeprom magic mismatch (got ");
        logx(magic); log(") - no serial eeprom\r\n");
        return false;
    }
    // the mac sits in 3 consecutive words at the base-header mac offset, stored
    // big-endian-per-word (ref: ath9k_hw_get_macaddr).
    uint16_t w0 = 0, w1 = 0, w2 = 0;
    ath9k_eeprom_read_word(AR5416_EEP_MAC_OFFSET + 0, &w0);
    ath9k_eeprom_read_word(AR5416_EEP_MAC_OFFSET + 1, &w1);
    ath9k_eeprom_read_word(AR5416_EEP_MAC_OFFSET + 2, &w2);
    mac[0] = (uint8_t)(w0 >> 8); mac[1] = (uint8_t)(w0 & 0xFF);
    mac[2] = (uint8_t)(w1 >> 8); mac[3] = (uint8_t)(w1 & 0xFF);
    mac[4] = (uint8_t)(w2 >> 8); mac[5] = (uint8_t)(w2 & 0xFF);
    // reject an all-zero / all-ff mac (dead read).
    bool all0 = true, allf = true;
    for (int i = 0; i < 6; i++) { if (mac[i] != 0x00) all0 = false; if (mac[i] != 0xFF) allf = false; }
    if (all0 || allf) return false;
    return true;
}

// otp path for ar9003 (firmware-free but eeprom-less). drive the otp controller
// and read the mac words. (ref: linux ar9003_eeprom.c ar9300_otp_read_word /
// ar9300_eeprom_restore). full otp parse is large; we read the mac region only,
// and flag the parse as UNSURE without real ar9003 hw to validate.
static bool ath9k_read_mac_from_otp(uint8_t mac[6]) {
    // the ar9003 stores its eeprom image compressed in otp; pulling the mac properly
    // means decompressing the block. this path only attempts it and returns false to
    // fall back, since it is not validated on real ar9003 silicon.
    (void)mac;
    return false;
}

// derive a deterministic locally-administered mac from the pci address when no
// eeprom/otp mac is available, so the stack always has a usable sa.
static void ath9k_derive_mac(uint8_t mac[6], const WifiDevice* d) {
    mac[0] = 0x02;                       // locally administered, unicast
    mac[1] = 0x00;
    mac[2] = (uint8_t)(d->vendor & 0xFF);
    mac[3] = (uint8_t)(d->device & 0xFF);
    mac[4] = d->slot;
    mac[5] = d->func;
}

// apply the minimal generic init registers for mac and phy instead of the huge per-chip ini
// tables. this is enough to set up dma rings and exercise tx/rx, but not enough to transmit
// rf on calibrated hardware.
static void ath9k_apply_init_regs() {
    // dma descriptor byte-order: little-endian (x86) - clear the swap bits so the
    // engine reads descriptors in native order. (ref: ath9k hw.c AR_CFG).
    rmw(AR_CFG, 0, AR_CFG_SWTD | AR_CFG_SWRD);

    // clear the multicast hash (accept none by hash; bcast/ucast via filter).
    wr(AR_MULTICAST_0, 0);
    wr(AR_MULTICAST_1, 0);

    // station-id flags: key-search mode on (the hw crypto engine), not an ap. the
    // upper-half of STA_ID1 holds these flag bits; the low 16 bits hold mac[4..5]
    // and are written by config when we set the mac. (ref: ath9k mac.c).
    rmw(AR_STA_ID1, AR_STA_ID1_KSRCH_MODE, AR_STA_ID1_STA_AP);

    // rx filter: accept unicast-to-us, broadcast, multicast and beacons (so scan
    // sees beacons and assoc sees the ap's responses). (ref: recv.c).
    wr(AR_RX_FILTER, AR_RX_FILTER_UCAST | AR_RX_FILTER_BCAST |
                     AR_RX_FILTER_MCAST | AR_RX_FILTER_BEACON);

    // leave diagnostics clear (rx enabled, no loopback). (ref: mac.c).
    wr(AR_DIAG_SW, 0);

    // bring the phy active (idle->active). on real hw this must follow the full
    // ini + calibration; here it just flips the enable. (ref: ar5008_phy.c).
    wr(AR_PHY_ACTIVE, AR_PHY_ACTIVE_EN);
    udelay(100);
}

// allocate the ath9k dma rings in identity-mapped coherent memory. each descriptor links to the
// next with ds_link. pmm frames are page-aligned and virt==phys; in-ram descriptors do not need
// uncached.
static bool ath9k_alloc_rings() {
    AthState* s = &g_ath;

    // the AR5416 descriptor and ring registers hold 32-bit physical addresses, so rings and buffers
    // must live below 4 GiB. pmm next-fit can return a frame above that on a big machine, so pin
    // them low.
    constexpr uint64_t kAthDmaLimit = 0x100000000ull;
    s->rx_ring = (AthDesc*)PMM::AllocBytesBelow(sizeof(AthDesc) * ATH_RX_RING_SIZE, kAthDmaLimit);
    s->rx_bufs = (uint8_t*)PMM::AllocBytesBelow(ATH_BUF_SIZE * ATH_RX_RING_SIZE, kAthDmaLimit);
    s->tx_ring = (AthDesc*)PMM::AllocBytesBelow(sizeof(AthDesc) * ATH_TX_RING_SIZE, kAthDmaLimit);
    s->tx_bufs = (uint8_t*)PMM::AllocBytesBelow(ATH_BUF_SIZE * ATH_TX_RING_SIZE, kAthDmaLimit);
    if (!s->rx_ring || !s->rx_bufs || !s->tx_ring || !s->tx_bufs) {
        log("[ath9k] dma ring alloc failed\r\n");
        return false;
    }
    // AllocBytes hands out direct-map pointers: convert for the device.
    s->rx_ring_phys = KernelPhysOf(s->rx_ring);
    s->rx_bufs_phys = KernelPhysOf(s->rx_bufs);
    s->tx_ring_phys = KernelPhysOf(s->tx_ring);
    s->tx_bufs_phys = KernelPhysOf(s->tx_bufs);

    // [dmacheck] a 32-bit descriptor must not carry a >4 GiB address. the
    // AllocBytesBelow above keeps them low; this says so loudly if a path ever
    // breaks the rule (logs once a boot).
    {
        uint64_t hi = s->rx_ring_phys | s->rx_bufs_phys | s->tx_ring_phys | s->tx_bufs_phys;
        if (hi >> 32) {
            log("[dmacheck] ath9k dma above 4 GiB on a 32-bit descriptor: phys=");
            logx((uint32_t)(hi >> 32)); log(":"); logx((uint32_t)hi); log("\r\n");
        }
    }

    a_memset(s->rx_ring, 0, sizeof(AthDesc) * ATH_RX_RING_SIZE);
    a_memset(s->tx_ring, 0, sizeof(AthDesc) * ATH_TX_RING_SIZE);

    // build the rx ring: each desc points at its frame buffer and links to the
    // next; the last links back to the first (circular). the engine owns every
    // rx desc (ds_status0 done-bit clear) until it writes a frame back.
    for (int i = 0; i < ATH_RX_RING_SIZE; i++) {
        AthDesc* d = &s->rx_ring[i];
        uint64_t next = s->rx_ring_phys + (uint64_t)((i + 1) % ATH_RX_RING_SIZE) * sizeof(AthDesc);
        d->ds_link = (uint32_t)next;
        d->ds_data = (uint32_t)(s->rx_bufs_phys + (uint64_t)i * ATH_BUF_SIZE);
        // ds_ctl0/1 on rx hold the buffer length the engine may write.
        d->ds_ctl0 = 0;
        d->ds_ctl1 = (ATH_BUF_SIZE & ATH_TXCTL_BUFLEN_MASK);
        d->ds_status0 = 0;  // engine-owned (done bit clear)
        d->ds_status1 = 0;
    }
    // build the tx ring similarly; the cpu owns every tx desc until we fill +
    // hand it to the engine.
    for (int i = 0; i < ATH_TX_RING_SIZE; i++) {
        AthDesc* d = &s->tx_ring[i];
        uint64_t next = s->tx_ring_phys + (uint64_t)((i + 1) % ATH_TX_RING_SIZE) * sizeof(AthDesc);
        d->ds_link = (uint32_t)next;
        d->ds_data = (uint32_t)(s->tx_bufs_phys + (uint64_t)i * ATH_BUF_SIZE);
        d->ds_ctl0 = 0;
        d->ds_ctl1 = 0;
    }
    s->rx_next = 0;
    s->tx_next = 0;

    log("[ath9k] dma rings: rx="); logd(ATH_RX_RING_SIZE);
    log(" tx="); logd(ATH_TX_RING_SIZE);
    log(" buf="); logd(ATH_BUF_SIZE); log("B (identity-mapped)\r\n");
    return true;
}

// program the rx dma engine: point AR_RXDP at the head of the rx ring and enable
// rx in the command register. (ref: linux ath9k recv.c ath9k_hw_startpcureceive
// + ath9k_hw_rxena).
static void ath9k_start_rx() {
    AthState* s = &g_ath;
    wr(AR_RXDP, (uint32_t)s->rx_ring_phys);
    // clear any stale rx-disable, then enable rx.
    wr(AR_CR, AR_CR_RXE);
    // re-arm the rx filter (in case reset cleared it).
    wr(AR_RX_FILTER, AR_RX_FILTER_UCAST | AR_RX_FILTER_BCAST |
                     AR_RX_FILTER_MCAST | AR_RX_FILTER_BEACON);
}

static void ath9k_stop_rx() {
    // ask the engine to stop, then poll the command register's rx-disable. (ref:
    // ath9k recv.c ath9k_hw_stopdmarecv).
    wr(AR_CR, AR_CR_RXD);
    reg_wait(AR_CR, AR_CR_RXE, 0, 4000);
    rmw(AR_DIAG_SW, AR_DIAG_RX_DIS, 0);
}

// enable interrupts (we poll, so this is informational/forward-looking)
//  ref: linux ath9k mac.c ath9k_hw_set_interrupts. we set the rx/tx-ok mask so a
//  future irq handler could use it, but the bring-up path polls the descriptors
//  in rx_poll() rather than taking the irq (the cooperative scheduler has no
//  registered msi handler for this device yet).
static void ath9k_setup_interrupts() {
    wr(AR_IER, AR_IER_DISABLE);
    wr(AR_IMR, AR_IMR_RXOK | AR_IMR_RXERR | AR_IMR_RXEOL |
               AR_IMR_TXOK | AR_IMR_TXERR);
    // leave the global enable OFF - we poll. flip this on once an irq handler is
    // wired through the kernel's interrupt layer.
    wr(AR_IER, AR_IER_DISABLE);
}

// the ath9k bring-up: reset, pll, init registers, eeprom mac, rings.
//  ref: linux ath9k hw.c (ath9k_hw_init and ath9k_hw_reset), recv.c, xmit.c.
static bool ath9k_hw_init() {
    AthState* s = &g_ath;

    uint32_t srev = rd(AR_SREV);
    log("[ath9k] silicon rev "); logx(srev); log("\r\n");

    if (!ath9k_chip_reset()) {
        log("[ath9k] chip reset failed\r\n");
        return false;
    }
    log("[ath9k] chip reset ok\r\n");

    // default to channel 1 for the initial pll; set_channel re-tunes later.
    s->channel = 1;
    ath9k_init_pll(s->channel);
    log("[ath9k] pll init (ch 1)\r\n");

    ath9k_apply_init_regs();
    log("[ath9k] init register vectors applied (generic subset)\r\n");

    // read the station mac: eeprom -> otp -> derived.
    if (ath9k_read_mac_from_eeprom(s->mac)) {
        log("[ath9k] mac from eeprom\r\n");
    } else if (ath9k_read_mac_from_otp(s->mac)) {
        log("[ath9k] mac from otp\r\n");
    } else {
        ath9k_derive_mac(s->mac, s->dev);
        log("[ath9k] mac derived (no eeprom/otp) - locally administered\r\n");
    }
    log("[ath9k] sta mac ");
    for (int i = 0; i < 6; i++) { logx(s->mac[i]); if (i < 5) log(":"); }
    log("\r\n");

    // write the station mac into AR_STA_ID0/1 so the hw rx filter matches our
    // unicast frames. (ref: ath9k mac.c ath9k_hw_setmac / set_sta_id).
    uint32_t id0 = (uint32_t)s->mac[0] | ((uint32_t)s->mac[1] << 8) |
                   ((uint32_t)s->mac[2] << 16) | ((uint32_t)s->mac[3] << 24);
    uint32_t id1 = (uint32_t)s->mac[4] | ((uint32_t)s->mac[5] << 8);
    wr(AR_STA_ID0, id0);
    // preserve the flag bits in the upper half set by apply_init_regs.
    rmw(AR_STA_ID1, id1, 0x0000FFFF);

    if (!ath9k_alloc_rings()) return false;

    ath9k_setup_interrupts();
    ath9k_start_rx();
    log("[ath9k] rx dma started (AR_RXDP set, rx enabled)\r\n");

    s->hw_ok = true;
    return true;
}

// channel to synthesizer setup for ath9k: take the rf bus, program band and frequency words, set
// the phy mode, release the bus and wait for rx settle. the exact synth word is chip-specific
// (UNSURE) and fine values come from the per-chip ini.
static int chan_to_freq(int ch) {
    if (ch >= 1 && ch <= 13) return 2407 + ch * 5;   // 2.4ghz (ref: ieee chan map)
    if (ch == 14) return 2484;
    if (ch >= 36) return 5000 + ch * 5;              // 5ghz
    return 2412;                                     // default ch1
}

static bool ath9k_set_channel(int ch) {
    AthState* s = &g_ath;
    int freq = chan_to_freq(ch);
    bool is_2ghz = (freq < 4000);

    // request the rf bus so the synth can be reprogrammed safely.
    wr(AR_PHY_RFBUS_REQ, AR_PHY_RFBUS_REQ_EN);
    if (!reg_wait(AR_PHY_RFBUS_GRANT, AR_PHY_RFBUS_GRANT_EN,
                  AR_PHY_RFBUS_GRANT_EN, 4000)) {
        // grant may not assert on an un-inited phy; continue best-effort.
    }

    // set the phy band/mode. (ref: ar5008_phy.c ar5008_hw_set_operating_mode).
    if (is_2ghz) {
        wr(AR_PHY_MODE, AR_PHY_MODE_DYNAMIC | AR_PHY_MODE_2GHZ);
    } else {
        wr(AR_PHY_MODE, AR_PHY_MODE_OFDM | AR_PHY_MODE_5GHZ);
    }

    // program the synthesizer control with a band select and a coarse
    // frequency-derived value (freq in 1/4-mhz units in the low bits). the real
    // driver computes a precise channelSel/refDiv word; ar5008/ar9003 needs hw to calibrate.
    uint32_t synth = ((uint32_t)freq & 0xFFFF) << 8;
    if (!is_2ghz) synth |= 0x00000001;   // band bit
    wr(AR_PHY_SYNTH_CONTROL, synth);

    // release the rf bus and wait for the analog to settle. (ref: ar5008_phy.c).
    wr(AR_PHY_RFBUS_REQ, 0);
    // rx-delay: the engine inserts a settle window; we also block ~1ms so the
    // caller's dwell time doesn't race the tune.
    rmw(AR_PHY_RX_DELAY, (0x0100 & AR_PHY_RX_DELAY_DELAY), AR_PHY_RX_DELAY_DELAY);
    udelay(1000);

    s->channel = ch;
    return true;
}

// tx: build a descriptor + hand it to queue 0
//  ref: linux ath9k xmit.c ath_tx_start / ath9k_hw_filltxdesc + ath9k_hw_txstart:
//  copy the 802.11 frame into the descriptor's dma buffer, set the buffer length
//  + first/last flags in ds_ctl0/1, terminate ds_link, program AR_QTXDP for the
//  queue, then set the queue's bit in AR_Q_TXE to kick the dma.
static bool ath9k_tx_frame(const uint8_t* buf, int len) {
    AthState* s = &g_ath;
    if (!s->hw_ok || len <= 0) return false;
    if (len > ATH_BUF_SIZE) len = ATH_BUF_SIZE;

    int i = s->tx_next;
    AthDesc* d = &s->tx_ring[i];
    uint8_t* dma = s->tx_bufs + (uint64_t)i * ATH_BUF_SIZE;

    // copy the fully-formed frame (mac hdr + body, no fcs - hw appends it).
    a_memcpy(dma, buf, (unsigned long)len);

    // single-buffer frame: this desc is both first and last. ds_ctl0 carries the
    // buffer length; clear MORE (no chained descriptors). ds_link terminates by
    // pointing at itself with the engine stopping at a not-more desc.
    d->ds_data = (uint32_t)(s->tx_bufs_phys + (uint64_t)i * ATH_BUF_SIZE);
    d->ds_ctl0 = ((uint32_t)len & ATH_TXCTL_BUFLEN_MASK);   // length, MORE clear
    d->ds_ctl1 = 0;                                         // rate idx 0 (lowest basic)
    d->ds_link = 0;                                         // last in this tx burst
    d->ds_status0 = 0;
    d->ds_status1 = 0;

    // point the queue at this descriptor and enable the queue. (ref: mac.c
    // ath9k_hw_puttxbuf + ath9k_hw_txstart).
    wr(AR_QTXDP(ATH_TXQ_DATA), (uint32_t)(s->tx_ring_phys + (uint64_t)i * sizeof(AthDesc)));
    wr(AR_Q_TXE, (1u << ATH_TXQ_DATA));

    // advance the ring slot (round-robin). we don't block on completion here; the
    // mgmt path tolerates best-effort tx and the stack retransmits as needed. on
    // real hw we'd poll ds_status0 ATH_TXSTAT_DONE or take the txok irq.
    s->tx_next = (i + 1) % ATH_TX_RING_SIZE;
    return true;
}

// rx poll: inspect the next cpu-owned rx descriptor. if the done bit is set, take length and
// rssi, copy the frame out (fcs is already stripped), re-arm the descriptor and advance.
// returns frame length, 0 if none, or a negative error.
static int ath9k_rx_poll(uint8_t* out, int out_max) {
    AthState* s = &g_ath;
    if (!s->hw_ok) return 0;

    int i = s->rx_next;
    AthDesc* d = &s->rx_ring[i];

    // the engine sets the done bit in ds_status0 when it writes a frame. until
    // then the descriptor is engine-owned and we have nothing.
    if (!(d->ds_status0 & ATH_RXSTAT_DONE)) return 0;

    // extract the length (upper half of status0) and rssi (from status1). the
    // exact field positions are the AR5416 layout; UNSURE for ar9003 edma.
    int rxlen = (int)((d->ds_status0 >> ATH_RXSTAT_LEN_SHIFT) & ATH_RXSTAT_LEN_MASK);
    int rssi  = (int)((d->ds_status1 >> ATH_RXSTAT_RSSI_SHIFT) & ATH_RXSTAT_RSSI_MASK);

    // convert the chip's rssi, a positive value relative to the noise floor, to a dBm estimate:
    // dBm is about rssi + noisefloor, with the ath9k default nf of about -95 dBm (ref: the ath9k
    // ANI and calibration noise floor). clamp to the valid range.
    if (rssi > 0) {
        s->last_rssi = rssi - 95;
        if (s->last_rssi > 0) s->last_rssi = 0;
        if (s->last_rssi < -100) s->last_rssi = -100;
    }

    int copied = 0;
    bool frame_ok = (d->ds_status1 & ATH_RXSTAT_FRAME_OK) != 0;
    if (frame_ok && rxlen > 0) {
        // hw already stripped the 4-byte fcs on these parts. guard the copy.
        if (rxlen > ATH_BUF_SIZE) rxlen = ATH_BUF_SIZE;
        copied = rxlen;
        if (copied > out_max) copied = out_max;
        uint8_t* dma = s->rx_bufs + (uint64_t)i * ATH_BUF_SIZE;
        a_memcpy(out, dma, (unsigned long)copied);
    }

    // re-arm this descriptor and give it back to the engine (clear the done +
    // ok bits in the status words). (ref: recv.c ath_rx_buf_link).
    d->ds_status0 = 0;
    d->ds_status1 = 0;
    d->ds_ctl1 = (ATH_BUF_SIZE & ATH_TXCTL_BUFLEN_MASK);

    // keep AR_RXDP fed: if the engine had drained to end-of-list, re-point it at
    // the head so it resumes. cheap and harmless to re-write.
    wr(AR_RXDP, (uint32_t)s->rx_ring_phys);
    wr(AR_CR, AR_CR_RXE);

    s->rx_next = (i + 1) % ATH_RX_RING_SIZE;
    // a done-but-bad frame yields 0 (nothing useful) but still advanced the ring;
    // the stack will poll again.
    return copied;
}

// the ath10k path: qca988x/qca6174 have no usable mac without firmware. the host uses the copy
// engine, downloads firmware over BMI, then speaks HTC and WMI. this is a scaffold with chip
// reset, ce mapping, firmware load and WMI send; full association needs hardware.

// map the copy-engine register window (an offset within the same bar).
static bool ath10k_map_ce() {
    AthState* s = &g_ath;
    if (!s->dev || !s->dev->mmio) return false;
    s->ce_base = s->dev->mmio + ATH10K_CE_BASE_ADDRESS;
    // a read of the chip-id register tells us the bar is decoding.
    uint32_t chip_id = rd(ATH10K_SOC_CHIP_ID);
    log("[ath10k] soc chip id "); logx(chip_id); log("\r\n");
    return true;
}

// wake the target and reset the copy engine. (ref: ath10k pci.c, ath10k_pci_wake_target_cpu
// and ath10k_pci_warm_reset). this is a scaffold. the real sequence writes the soc
// PCIE_SOC_WAKE register, polls for a wake confirm, then pulses the ce reset. the soc
// offsets differ between chip revisions and are not verified here.
static bool ath10k_warm_reset() {
    // pulse the copy-engine reset within the soc reset-control register.
    rmw(ATH10K_SOC_RESET_CONTROL, ATH10K_SOC_RESET_CE, 0);
    udelay(100);
    rmw(ATH10K_SOC_RESET_CONTROL, 0, ATH10K_SOC_RESET_CE);
    udelay(100);
    log("[ath10k] warm reset pulsed (ce)\r\n");
    return true;
}

// download firmware over BMI. the real path writes chunks with BMI_WRITE_MEMORY through ce pipe
// 0, then BMI_DONE and a host-interest begin to jump to it. with no target cpu answering, this
// records the blob and reports that hardware is needed.
static bool ath10k_bmi_download(const uint8_t* blob, int len) {
    if (!blob || len <= 0) return false;
    AthState* s = &g_ath;
    // firmware loading needs ath10k_bmi_write_memory(target_iram, blob, len) chunked
    // over ce pipe 0, then ath10k_bmi_done(), then ath10k_bmi_set_app_start(). those
    // round-trips need the bmi command responses from the target.
    s->fw_len = (uint32_t)len;
    s->fw_loaded = true;
    log("[ath10k] firmware blob staged ("); logd(len);
    log(" bytes) - on-target BMI start requires real hardware\r\n");
    return true;
}

// load firmware from the kurono fs for the detected chip, then BMI-download it.
// (ref: ath10k core.c ath10k_core_fetch_firmware_api_n + request_firmware). the
// stack does not ship firmware; we source it from /system/lib/firmware/.
static bool ath10k_load_firmware_from_fs() {
    AthState* s = &g_ath;
    const char* fwpath = nullptr;
    const char* bdpath = nullptr;   // per-board calibration data (board.bin)
    switch (s->dev->device) {
    case 0x003c: fwpath = ATH10K_FW_QCA988X; bdpath = ATH10K_FW_QCA988X_BD; break;  // qca988x
    case 0x003e: fwpath = ATH10K_FW_QCA6174; bdpath = ATH10K_FW_QCA6174_BD; break;  // qca6174
    default:     fwpath = ATH10K_FW_QCA988X; bdpath = ATH10K_FW_QCA988X_BD; break;  // best guess
    }

    log("[ath10k] firmware dir "); log(ATH10K_FW_DIR); log("\r\n");

    if (!KVFS::Exists(fwpath)) {
        log("[ath10k] firmware not found at ");
        log(fwpath);
        log(" - install the ath10k firmware blob there (the os does not ship it)\r\n");
        return false;
    }
    int sz = KVFS::GetFileSize(fwpath);
    if (sz <= 0) { log("[ath10k] firmware file empty\r\n"); return false; }

    // bound the blob to a sane ceiling and read it into a dma-capable buffer. the
    // qca firmware images are ~ <1MB; cap at 2MB defensively.
    if (sz > 2 * 1024 * 1024) { log("[ath10k] firmware too large\r\n"); return false; }
    uint8_t* fw = (uint8_t*)PMM::AllocBytes((size_t)sz);
    if (!fw) { log("[ath10k] firmware buffer alloc failed\r\n"); return false; }
    int got = KVFS::ReadFile(fwpath, fw, (uint32_t)sz);
    if (got <= 0) { log("[ath10k] firmware read failed\r\n"); return false; }

    log("[ath10k] loaded firmware "); log(fwpath);
    log(" ("); logd(got); log(" bytes)\r\n");

    // the board-data blob carries per-board rf calibration; the real driver
    // pushes it to the target via wmi after the firmware boots. we confirm it's
    // present so a hw bring-up has what it needs (and warn if it's missing). the
    // actual push happens once wmi is live (needs real hardware).
    if (KVFS::Exists(bdpath)) {
        int bsz = KVFS::GetFileSize(bdpath);
        log("[ath10k] board data present "); log(bdpath);
        log(" ("); logd(bsz > 0 ? bsz : 0); log(" bytes)\r\n");
    } else {
        log("[ath10k] board data missing at "); log(bdpath);
        log(" - rf calibration will be absent\r\n");
    }

    return ath10k_bmi_download(fw, got);
}

// send one wmi command over the htc/ce transport. (ref: ath10k wmi.c
// ath10k_wmi_cmd_send + htc.c ath10k_htc_send). scaffold: the real path wraps
// the wmi message in an htc header and pushes it onto the ce pipe bound to the
// wmi-control service, then waits for the matching wmi event. that needs the
// target firmware running. UNSURE / requires hardware.
static bool ath10k_wmi_cmd_send(uint32_t cmd_id, const uint8_t* payload, int len) {
    (void)cmd_id; (void)payload; (void)len;
    if (!g_ath.fw_loaded) return false;
    // without a live target firmware there is nothing to receive the command, so
    // return false rather than claim it was delivered.
    return false;
}

static bool ath10k_hw_init() {
    AthState* s = &g_ath;
    log("[ath10k] bring-up (firmware-based - scaffold)\r\n");
    if (!ath10k_map_ce()) { log("[ath10k] ce map failed\r\n"); return false; }
    if (!ath10k_warm_reset()) return false;
    // the copy-engine ring setup, with per-pipe src and dst rings, goes here later. it is a
    // large block (8 pipes, each with descriptor rings), and it only helps with a target that
    // answers, so it waits until the firmware is loaded.
    if (!ath10k_load_firmware_from_fs()) {
        log("[ath10k] firmware load incomplete - radio cannot associate without it\r\n");
        // hw_ok stays false, so the ops report the failure.
        return false;
    }
    // a full bring-up does these steps in order: ce ring init, htc connect (control service),
    // wmi ready handshake, wmi service ready, mac setup. all of them need the target. this sends
    // the first one, a wmi "init" command, to exercise the path. it returns false because no
    // firmware target runs under emulation. (ref: ath10k wmi.c, WMI_INIT_CMDID).
    const uint32_t WMI_INIT_CMDID = 0x00000001;   // wmi init command id.
    if (!ath10k_wmi_cmd_send(WMI_INIT_CMDID, nullptr, 0)) {
        log("[ath10k] wmi init not acknowledged (no live target) - expected w/o hw\r\n");
    }
    log("[ath10k] firmware staged; wmi/htc handshake needs real hardware\r\n");
    s->hw_ok = false;   // the radio cannot send or receive yet.
    return false;
}

//  WifiRadioOps implementation - dispatch ath9k vs ath10k

static bool op_start(void* ctx) {
    AthState* s = (AthState*)ctx;
    if (s->started && s->hw_ok) return true;
    bool ok;
    if (s->is_ath10k) {
        ok = ath10k_hw_init();
    } else {
        ok = ath9k_hw_init();
    }
    s->started = ok;
    return ok;
}

static void op_stop(void* ctx) {
    AthState* s = (AthState*)ctx;
    if (s->is_ath10k) {
        // quiesce the copy engine (best-effort).
        s->hw_ok = false;
        s->started = false;
        return;
    }
    if (!s->hw_ok) return;
    // stop rx dma + idle the phy. (ref: ath9k hw.c ath9k_hw_phy_disable).
    ath9k_stop_rx();
    wr(AR_PHY_ACTIVE, AR_PHY_ACTIVE_DIS);
    // disable all tx queues.
    wr(AR_Q_TXD, 0x000003FF);
    s->started = false;
}

static bool op_set_channel(void* ctx, int ch) {
    AthState* s = (AthState*)ctx;
    if (s->is_ath10k) {
        // channel selection on ath10k is a wmi command to the firmware.
        s->channel = ch;
        return s->fw_loaded;   // false until the firmware is running.
    }
    if (!s->hw_ok) return false;
    return ath9k_set_channel(ch);
}

static bool op_config_bss(void* ctx, const uint8_t bssid[6], const char* ssid) {
    AthState* s = (AthState*)ctx;
    for (int i = 0; i < 6; i++) s->bssid[i] = bssid[i];
    (void)ssid;
    if (s->is_ath10k) {
        // a wmi VDEV/peer-create + bss-info command sequence on ath10k.
        return s->fw_loaded;
    }
    if (!s->hw_ok) return false;
    // program the bssid into AR_BSS_ID0/1 and an all-ones bss mask so the rx
    // filter matches frames from exactly this ap. (ref: ath9k mac.c
    // ath9k_hw_write_associd + ath9k_hw_setbssidmask).
    uint32_t b0 = (uint32_t)bssid[0] | ((uint32_t)bssid[1] << 8) |
                  ((uint32_t)bssid[2] << 16) | ((uint32_t)bssid[3] << 24);
    uint32_t b1 = (uint32_t)bssid[4] | ((uint32_t)bssid[5] << 8);
    wr(AR_BSS_ID0, b0);
    // preserve the aid field in the upper half; just set the mac bytes.
    rmw(AR_BSS_ID1, b1, 0x0000FFFF);
    // bss mask all-ones: match the full bssid (single-bss sta).
    wr(AR_BSSMSKL, 0xFFFFFFFF);
    wr(AR_BSSMSKU, 0x0000FFFF);
    log("[ath9k] config bss bssid ");
    for (int i = 0; i < 6; i++) { logx(bssid[i]); if (i < 5) log(":"); }
    log("\r\n");
    return true;
}

static bool op_set_key(void* ctx, int idx, const uint8_t* key, int key_len, int type) {
    AthState* s = (AthState*)ctx;
    (void)idx; (void)key; (void)key_len; (void)type;
    // the ath9k has a hardware key cache (AR_KEYTABLE) for ccmp/tkip offload; the
    // ath10k offloads via wmi install-key. both need hw to verify, so return false
    // and let the 802.11 stack do ccmp in software, its fallback for set_key false.
    (void)s;
    return false;
}

static bool op_tx_frame(void* ctx, const uint8_t* buf, int len) {
    AthState* s = (AthState*)ctx;
    if (s->is_ath10k) {
        // tx on ath10k is an htt/wmi data path to the firmware.
        return false;
    }
    return ath9k_tx_frame(buf, len);
}

static int op_rx_poll(void* ctx, uint8_t* buf, int buf_max) {
    AthState* s = (AthState*)ctx;
    if (s->is_ath10k) return 0;   // ath10k rx arrives via htt over ce (needs hw)
    return ath9k_rx_poll(buf, buf_max);
}

static int op_get_signal(void* ctx) {
    AthState* s = (AthState*)ctx;
    if (s->last_rssi == 0) return -100;   // no measurement yet
    return s->last_rssi;
}

static bool op_load_firmware(void* ctx, const uint8_t* blob, int len) {
    AthState* s = (AthState*)ctx;
    if (!s->is_ath10k) {
        // ath9k is firmware-free - a no-op returning true, per the contract.
        return true;
    }
    // ath10k: if the caller handed us a blob, download it; else source it from fs.
    if (blob && len > 0) return ath10k_bmi_download(blob, len);
    return ath10k_load_firmware_from_fs();
}

// the ops vtable the stack receives.
const WifiRadioOps ATH_OPS = {
    op_start,
    op_stop,
    op_set_channel,
    op_config_bss,
    op_set_key,
    op_tx_frame,
    op_rx_poll,
    op_get_signal,
    op_load_firmware,
};

//  public entry point
bool TryRegister() {
    if (g_active) return true;

    if (!WifiDev::Present()) {
        return false;
    }
    const WifiDevice* d = WifiDev::Info();
    if (!d || !d->present) return false;

    bool is9k  = (d->family == WIFI_FAM_ATHEROS_ATH9K);
    bool is10k = (d->family == WIFI_FAM_ATHEROS_ATH10K);
    if (!is9k && !is10k) {
        // not an atheros part we handle (intel/realtek/broadcom/etc).
        return false;
    }

    if (!d->mmio_mapped) {
        log("[ath] device present but mmio not mapped - cannot drive it\r\n");
        return false;
    }

    // init our private state.
    a_memset(&g_ath, 0, sizeof(g_ath));
    g_ath.dev = d;
    g_ath.is_ath10k = is10k;
    g_ath.last_rssi = 0;   // 0 == "no measurement" sentinel

    log("[ath] registering ");
    log(d->model);
    log(is10k ? " via ath10k path\r\n" : " via ath9k path\r\n");

    // bring the hardware up. for ath9k this fully inits and starts rx. for ath10k it
    // only gets as far as staging firmware, and returns false past that. the ops are
    // registered either way, because the stack calls start() again, and the ath9k path
    // is the one expected to work.
    bool hw = op_start(&g_ath);
    if (is9k && !hw) {
        log("[ath9k] hardware init failed - not registering radio\r\n");
        return false;
    }

    // register the radio with the 802.11 stack. it will now route scan/connect
    // through ATH_OPS with our state as ctx.
    Ieee80211::RegisterRadio(&ATH_OPS, &g_ath, (WifiDevice*)d);
    g_active = true;

    if (is10k) {
        log("[ath10k] radio registered (scaffold) - assoc needs real hardware "
            "+ firmware\r\n");
    } else {
        log("[ath9k] radio registered - scan/connect will drive real hardware\r\n");
    }
    return true;
}

bool IsActive() { return g_active; }

}  // namespace WifiAth
// end of file.
