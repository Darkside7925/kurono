// read-only dump of the i915 family (argv d44dump). The register list is in i915_d44_regs.h.

#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/string.h>
#include <linux/io.h>
#include <linux/errno.h>

#include "kimpl/lx_kshim.h"
#include "kimpl/lx_broker.h"
#include "tests/i915_d44_regs.h"
#include "drm/i915_model.h"

// a read-only dump (kurono.kld.d44dump=1) that never loads i915. it reads config
// space, status registers through the kurono.kld.bar=ro map, and the vbt.
static void d44_line(const char *s) { lx_log(s); }

// vbt dvo_port codes for display ver >= 13 (xelpd_port_mapping).
static const char *d44_port(u8 dvo)
{
    switch (dvo) {
    case 10: case 0: return "A";
    case 7:  case 1: return "B";
    case 13: case 14: return "TC1";
    case 15: case 16: return "TC2";
    case 17: case 18: return "TC3";
    case 19: case 20: return "TC4";
    default: return "?";
    }
}

static void d44_vbt(const u8 *v, unsigned long max)
{
    char b[200];
    u16 vbt_size, bdb_off, bdb_ver, bdb_hdr, bdb_size;
    if (max < 48 || memcmp(v, "$VBT", 4)) {
        d44_line("[d44] vbt: no $VBT signature\n");
        return;
    }
    vbt_size = (u16)(v[24] | (v[25] << 8));
    bdb_off = (u16)(v[28] | (v[29] << 8));
    if (vbt_size > max || bdb_off + 22 > vbt_size) {
        d44_line("[d44] vbt: header out of bounds\n");
        return;
    }
    bdb_ver = (u16)(v[bdb_off + 16] | (v[bdb_off + 17] << 8));
    bdb_hdr = (u16)(v[bdb_off + 18] | (v[bdb_off + 19] << 8));
    bdb_size = (u16)(v[bdb_off + 20] | (v[bdb_off + 21] << 8));
    snprintf(b, sizeof(b), "[d44] vbt: size %u, bdb version %u, bdb size %u\n", vbt_size, bdb_ver, bdb_size);
    d44_line(b);
    for (u32 i = bdb_off + bdb_hdr; i + 3 <= (u32)bdb_off + bdb_size && i + 3 <= vbt_size; ) {
        u8 id = v[i];
        u16 sz = (u16)(v[i + 1] | (v[i + 2] << 8));
        const u8 *d = v + i + 3;
        if (i + 3 + sz > vbt_size)
            break;
        snprintf(b, sizeof(b), "[d44] vbt block %u size %u\n", id, sz);
        d44_line(b);
        if (id == 2 && sz >= 5) {
            u8 csz = d[4];
            for (u32 c = 5; csz >= 34 && c + csz <= sz; c += csz) {
                const u8 *ch = d + c;
                u16 type = (u16)(ch[2] | (ch[3] << 8));
                if (!type)
                    continue;
                snprintf(b, sizeof(b),
                         "[d44] vbt child: port %s handle 0x%04x type 0x%04x (%s%s%s%s) dvo_port %u ddc_pin %u aux 0x%02x lanes %u typec %u tbt %u\n",
                         d44_port(ch[16]), ch[0] | (ch[1] << 8), type,
                         (type & (1u << 2)) ? "dp " : "", (type & (1u << 12)) ? "internal/edp " : "",
                         ((type & (1u << 4)) && !(type & (1u << 11))) ? "hdmi " : "",
                         (type & (1u << 4)) ? "tmds" : "",
                         ch[16], ch[19], ch[25], (ch[23] >> 6) + 1, ch[33] & 1, (ch[33] >> 1) & 1);
                d44_line(b);
            }
        }
        i += 3 + sz;
    }
}

static void d44_opregion(unsigned int bdf)
{
    char b[200];
    u32 asls = (u32)lx_broker_cfg_read(bdf, 0xFC, 4);
    void *va;
    long rc;
    const u8 *o;
    unsigned long bytes;
    snprintf(b, sizeof(b), "[d44] asls 0x%08x\n", asls);
    d44_line(b);
    if (!asls)
        return;
    va = lx_os_reserve(20 * 4096);
    rc = va ? lx_broker_call(LX_KLD_OP_OPREGION_MAP, (unsigned long)va, bdf, 0, 0) : -1;
    if (rc < 0) {
        d44_line("[d44] opregion: broker refused the copy\n");
        return;
    }
    o = (const u8 *)va + (rc & 0xfff);
    bytes = (unsigned long)rc >> 12;
    {
        u32 over = o[0x14] | (o[0x15] << 8) | (o[0x16] << 16) | ((u32)o[0x17] << 24);
        u32 mbox = o[0x58] | (o[0x59] << 8) | (o[0x5a] << 16) | ((u32)o[0x5b] << 24);
        u64 rvda = 0;
        u32 rvds = o[0x3c2] | (o[0x3c3] << 8) | (o[0x3c4] << 16) | ((u32)o[0x3c5] << 24);
        for (int i = 0; i < 8; i++)
            rvda |= (u64)o[0x3ba + i] << (8 * i);
        snprintf(b, sizeof(b), "[d44] opregion: copy %lu bytes, version %u.%u.%u mboxes 0x%x rvda 0x%llx rvds %u\n",
                 bytes, over >> 24, (over >> 16) & 0xff, (over >> 8) & 0xff, mbox,
                 (unsigned long long)rvda, rvds);
        d44_line(b);
        // the broker's copy puts an rvda vbt right behind the 8 KiB region.
        if ((over >> 24) >= 2 && (mbox & 0x4) && rvda && rvds && bytes > 8192) {
            d44_line("[d44] vbt from rvda\n");
            d44_vbt(o + 8192, bytes - 8192);
        } else {
            d44_line("[d44] vbt from mailbox 4\n");
            d44_vbt(o + 0x400, (mbox & 0x10) ? 0x1800 : 0x1c00);
        }
    }
}

int kld_i915_d44_dump(void)
{
    char b[200];
    long bdf = lx_broker_pci_find(0x8086, 0x7d67, 0);
    unsigned long len;
    void *va;
    long rc;
    if (bdf < 0) {
        d44_line("[d44] no 8086:7d67 granted\n");
        return -ENODEV;
    }
    snprintf(b, sizeof(b), "[d44] device at %02lx:%02lx.%lx\n", (bdf >> 16) & 0xff, (bdf >> 8) & 0xff, bdf & 7);
    d44_line(b);
    for (int off = 0; off < 256; off += 16) {
        snprintf(b, sizeof(b), "[d44] cfg %02x: %08lx %08lx %08lx %08lx\n", off,
                 lx_broker_cfg_read(bdf, off, 4), lx_broker_cfg_read(bdf, off + 4, 4),
                 lx_broker_cfg_read(bdf, off + 8, 4), lx_broker_cfg_read(bdf, off + 12, 4));
        d44_line(b);
    }
    len = (unsigned long)lx_broker_bar_size(bdf, 0);
    if (len > (16ul << 20))
        len = 16ul << 20;
    va = len ? lx_os_reserve(len) : NULL;
    rc = va ? lx_broker_call(LX_KLD_OP_MAP_BAR, (unsigned long)bdf, 0, (unsigned long)va, len) : -1;
    if (rc < 0) {
        d44_line("[d44] bar0 map refused\n");
    } else {
        if (i915_model_on())
            i915_model_set_bar0((unsigned long)va, len);   // model runs only
        for (unsigned i = 0; i < sizeof(d44_regs) / sizeof(d44_regs[0]); i++) {
            u32 v = readl((char *)va + d44_regs[i].off);   // a load only
            snprintf(b, sizeof(b), "[d44] reg %06x %-24s %08x  (%s)\n", d44_regs[i].off, d44_regs[i].name, v, d44_regs[i].why);
            d44_line(b);
        }
        {
            u32 gmd = readl((char *)va + 0x0510a0), ggc = readl((char *)va + 0x108040) & 0xffff;
            u32 pw = readl((char *)va + 0x045404) | readl((char *)va + 0x045400);
            u32 gms = (ggc >> 8) & 0xff, ggms = (ggc >> 6) & 3, dsm_mb = 0;
            if (gms <= 4) dsm_mb = gms * 32;
            else if (gms >= 0xf0 && gms <= 0xfe) dsm_mb = (gms - 0xf0 + 1) * 4;
            snprintf(b, sizeof(b), "[d44] fact display ip %u.%u step %u\n", gmd >> 22, (gmd >> 14) & 0xff, gmd & 0x3f);
            d44_line(b);
            snprintf(b, sizeof(b), "[d44] fact ggtt %u MiB, stolen (dsm) %u MiB (ggc 0x%04x)\n", ggms ? 1u << ggms : 0, dsm_mb, ggc);
            d44_line(b);
            snprintf(b, sizeof(b), "[d44] fact power wells on: pw1 %u pw2 %u pwA %u pwB %u pwC %u pwD %u\n",
                     pw & 1, (pw >> 2) & 1, (pw >> 10) & 1, (pw >> 12) & 1, (pw >> 14) & 1, (pw >> 16) & 1);
            d44_line(b);
            snprintf(b, sizeof(b), "[d44] fact live status: sdeisr 0x%08x pica 0x%08x\n",
                     readl((char *)va + 0x0c4000), readl((char *)va + 0x16fe50));
            d44_line(b);
        }
    }
    d44_opregion((unsigned int)bdf);
    d44_line("[d44] dump done, nothing written; container exits\n");
    return -ENODEV;
}

// end of file.
