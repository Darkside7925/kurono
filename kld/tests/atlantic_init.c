// atlantic family init and the in-container aquantia register model.

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/io.h>
#include <linux/pci.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/delay.h>

#include "kimpl/lx_kshim.h"

extern int init_module(void);
extern void lx_result(const char *s);

#define ATL_BAR_LEN 0x20000u

#define FW_MEM_BYTES 0x4000u
#define FW_MBOX_ADDR 0x1000u
#define FW_RPC_ADDR 0x2000u
#define FW_SET_ADDR 0x3000u
#define FW_EFUSE_ADDR 0x80u

static int g_model_on;
static u32 g_reg[ATL_BAR_LEN / 4];
static u32 g_fw_mem[FW_MEM_BYTES / 4];
static u32 g_mif_addr, g_mif_cmd, g_mif_val;
static u32 g_ctrl2;
static u32 g_irq_mask, g_irq_status;
static u32 g_tx_head, g_rx_head;
static int g_tx_frames, g_rx_frames;
static u8 g_rx_buf[2048];
static int g_rx_len;
static volatile int g_tap_hits;

static u32 rd32(u32 o) { return g_reg[(o & ~3u) / 4]; }
static void wr32(u32 o, u32 v) { g_reg[(o & ~3u) / 4] = v; }
static u32 fmem_r(u32 a) { return a + 4 <= FW_MEM_BYTES ? g_fw_mem[a / 4] : 0; }
static void fmem_w(u32 a, u32 v) { if (a + 4 <= FW_MEM_BYTES) g_fw_mem[a / 4] = v; }
static u32 le32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static void wle16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void wle32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }
static u64 le64(const u8 *p) { return (u64)le32(p) | ((u64)le32(p + 4) << 32); }
static unsigned ring_size(u32 reg) { unsigned n = ((rd32(reg) & 0x1ff8u) >> 3) * 8u; return n ? n : 2048u; }

static void model_irq(void)
{
    int irq = lx_pci_sim_irq();
    if (irq <= 0)
        irq = lx_irq_last_soft();
    if (irq > 0)
        lx_irq_raise_soft((unsigned int)irq);
}

static void model_rx(const u8 *src, unsigned len)
{
    u64 base = (u64)rd32(0x5b00u) | ((u64)rd32(0x5b04u) << 32);
    unsigned n = ring_size(0x5b08u);
    u8 *ring = base ? lx_bus_to_va(base) : NULL;
    if (!ring)
        return;
    if (len > sizeof(g_rx_buf) - 4)
        len = sizeof(g_rx_buf) - 4;
    u8 *d = ring + (g_rx_head % n) * 16u;
    u64 pa = le64(d);
    u8 *dst = pa ? lx_bus_to_va(pa) : NULL;
    if (!dst)
        return;
    memcpy(dst, src, len);
    memset(d, 0, 16);
    wle16(d + 8, 0x0003u);       // dd + eop.
    wle16(d + 10, (u16)len);
    memcpy(g_rx_buf, src, len);
    g_rx_len = (int)len;
    g_rx_frames++;
    g_rx_head = (g_rx_head + 1u) % n;
    wr32(0x5b0cu, g_rx_head);
    if (g_irq_mask & 1u) {
        g_irq_status |= 1u;
        model_irq();
    }
}

static void model_tx(u32 tail)
{
    u64 base = (u64)rd32(0x7c00u) | ((u64)rd32(0x7c04u) << 32);
    unsigned n = ring_size(0x7c08u);
    u8 *ring = base ? lx_bus_to_va(base) : NULL;
    if (!ring)
        return;
    tail %= n;
    while (g_tx_head != tail) {
        u8 *d = ring + g_tx_head * 16u;
        u32 ctl = le32(d + 8);
        u32 len = (ctl & 0x000ffff0u) >> 4;
        if ((ctl & 0xfu) == 1u && len) {
            const u8 *src = le64(d) ? lx_bus_to_va(le64(d)) : NULL;
            if (src) {
                g_tx_frames++;
                model_rx(src, len);
            }
        }
        g_tx_head = (g_tx_head + 1u) % n;
    }
    wr32(0x7c0cu, g_tx_head);
}

static void model_tap(const unsigned char *data, unsigned int len)
{
    if (g_rx_len && (int)len == g_rx_len && !memcmp(data, g_rx_buf, len))
        g_tap_hits++;
}

static u64 model_read(void *ctx, unsigned long off, int size)
{
    (void)ctx;
    u32 o = (u32)off & ~3u;
    switch (o) {
    case 0x01c: return 2u;             // glb mif id, rev b0.
    case 0x018: return 0x02000000u;    // fw 2.x.
    case 0x200: return g_mif_cmd;
    case 0x208: return g_mif_addr;
    case 0x20c: return g_mif_val;
    case 0x334: return FW_RPC_ADDR;
    case 0x360: return FW_MBOX_ADDR;
    case 0x364: return FW_EFUSE_ADDR;
    case 0x36c: return g_ctrl2;
    case 0x370: return 0x100u;         // 1g link up.
    case 0x374: return g_ctrl2;        // fw mirrors the control bit.
    case 0x704: return 0x10u;          // daisy chain flb ready.
    case 0x3a8: return 1u;             // fw ram semaphore.
    case 0x2000: return g_irq_status;
    case 0x5b0c: return g_rx_head;
    case 0x7c0c: return g_tx_head;
    }
    return rd32(o);
}

static void model_write(void *ctx, unsigned long off, int size, u64 val)
{
    (void)ctx;
    u32 o = (u32)off & ~3u;
    u32 v = (u32)val;
    switch (o) {
    case 0x200:
        g_mif_cmd = v;
        if ((v & 0x8000u) && !(v & 0x4000u)) {
            g_mif_val = fmem_r(g_mif_addr);
            g_mif_addr += 4;
        } else if (v & 0x4000u) {
            fmem_w(g_mif_addr, g_mif_val);
            g_mif_addr += 4;
        }
        return;
    case 0x208: g_mif_addr = v; return;
    case 0x20c: g_mif_val = v; return;
    case 0x36c: g_ctrl2 = v; return;
    case 0x2050: g_irq_status &= ~v; return;
    case 0x2060: g_irq_mask |= v; return;
    case 0x2070: g_irq_mask &= ~v; return;
    case 0x5b10: wr32(o, v); return;
    case 0x7c10:
        wr32(o, v);
        model_tx(v);
        return;
    }
    wr32(o, v);
}

static void model_setup(void)
{
    struct lx_pci_sim_dev d;
    memset(g_reg, 0, sizeof(g_reg));
    memset(g_fw_mem, 0, sizeof(g_fw_mem));
    g_mif_addr = g_mif_cmd = g_mif_val = 0;
    g_ctrl2 = 0;
    g_irq_mask = g_irq_status = 0;
    g_tx_head = g_rx_head = 0;
    g_tx_frames = g_rx_frames = 0;
    g_rx_len = 0;
    g_tap_hits = 0;
    fmem_w(FW_MBOX_ADDR + 0x10cu, FW_SET_ADDR);
    fmem_w(FW_EFUSE_ADDR + 160u, 0x52540012u);
    fmem_w(FW_EFUSE_ADDR + 164u, 0x34660000u);
    memset(&d, 0, sizeof(d));
    d.vendor = 0x1d6a;
    d.device = 0x0001;
    d.subvendor = 0x1d6a;
    d.subdevice = 0x0001;
    d.class_code = 0x020000;
    d.revision = 2;
    d.config[0x00] = 0x6a; d.config[0x01] = 0x1d;
    d.config[0x02] = 0x01; d.config[0x03] = 0x00;
    d.config[0x08] = 0x02; d.config[0x09] = 0x00;
    d.config[0x0a] = 0x00; d.config[0x0b] = 0x02;
    d.config[0x2c] = 0x6a; d.config[0x2d] = 0x1d;
    d.config[0x2e] = 0x01; d.config[0x2f] = 0x00;
    d.bar0_len = ATL_BAR_LEN;
    d.irq = -1;
    if (lx_pci_sim_add(&d)) {
        lx_log("[atlanticm] sim pci add failed\n");
        return;
    }
    lx_mmio_sim_reset();
    if (lx_mmio_sim_claim((void *)lx_pci_sim_bar_phys(), ATL_BAR_LEN,
                          model_read, model_write, NULL)) {
        lx_log("[atlanticm] mmio claim failed\n");
        return;
    }
    g_model_on = 1;
    lx_log("[atlanticm] model device ready\n");
}

int kld_family_init(void)
{
    const char *m = lx_nic_model_name();
    if (m && !strcmp(m, "atlantic"))
        model_setup();
    return init_module();
}

void kld_family_after_probe(void)
{
    char line[128];
    if (!g_model_on || (lx_nic_model_name() && strcmp(lx_nic_model_name(), "atlantic")))
        return;
    for (int i = 0; i < 100 && lx_net_count() == 0; i++)
        msleep(50);
    int idx = lx_net_ifindex_name("eth0");
    struct net_device *dev = idx >= 0 ? __dev_get_by_index(NULL, idx) : NULL;
    if (!dev) {
        lx_result("FAIL no eth0");
        return;
    }
    static const u8 mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x66 };
    int mac_ok = !memcmp(dev->dev_addr, mac, 6);
    int rc = 0;
    for (int i = 0; i < 200 && !netif_carrier_ok(dev); i++)
        msleep(50);
    int link = netif_carrier_ok(dev);
    lx_net_tap("eth0", model_tap);
    u8 frame[60];
    memset(frame, 0, sizeof(frame));
    for (int i = 0; i < 6; i++) frame[i] = 0xff;
    for (int i = 0; i < 6; i++) frame[6 + i] = mac[i];
    frame[12] = 0x88; frame[13] = 0xb5;
    const char mark[] = "KURONO-ATLANTIC-MODEL";
    memcpy(frame + 14, mark, sizeof(mark));
    rc = lx_net_send_name("eth0", frame, sizeof(frame));
    for (int i = 0; i < 200 && g_tap_hits == 0; i++)
        msleep(10);
    snprintf(line, sizeof(line), "%s mac=%d link=%d tx=%d rx=%d tap=%d rc=%d",
             (mac_ok && link && g_tx_frames > 0 && g_rx_frames > 0 && g_tap_hits > 0) ? "PASS" : "FAIL",
             mac_ok, link, g_tx_frames, g_rx_frames, g_tap_hits, rc);
    lx_log("[atlanticm] ");
    lx_log_line(line);
    lx_result(line);
}
