// regmaptest: host-run test of the unmodified drivers/base/regmap core.
// The container links upstream regmap.c, regcache.c and all three cache backends (flat, rbtree,
// maple), with only the bottom-layer providers in lx_emul. No device and no broker is needed, so
// make driver=regmaptest builds a static ELF that runs on Linux:
//
//   ./build/regmaptest/kld-regmaptest.elf
//   [regmaptest] N/N PASS
//
// The register backend is a caller-supplied reg_read and reg_write pair, which is exactly what
// i2c-designware's devm_regmap_init(dev, NULL, dev, &cfg) uses.

#include <linux/kernel.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "kimpl/lx_kshim.h"

#define R_MAX   256              /* fake registers, 32-bit, stride 4 */
#define R_LIMIT 0x3fc            /* max_register for the first map */

struct fake_regs {
    u32 val[R_MAX];
    int reads;
    int writes;
};

static int fake_read(void *ctx, unsigned int reg, unsigned int *val)
{
    struct fake_regs *f = ctx;
    if (reg % 4 || reg / 4 >= R_MAX)
        return -EIO;
    f->reads++;
    *val = f->val[reg / 4];
    return 0;
}

static int fake_write(void *ctx, unsigned int reg, unsigned int val)
{
    struct fake_regs *f = ctx;
    if (reg % 4 || reg / 4 >= R_MAX)
        return -EIO;
    f->writes++;
    f->val[reg / 4] = val;
    return 0;
}

static const struct reg_default defaults[] = {
    { 0x40, 0x11111111 }, { 0x44, 0x22222222 },
    { 0x48, 0x33333333 }, { 0x4c, 0x44444444 },
};

static struct regmap_config cfg_base(void)
{
    struct regmap_config c;
    memset(&c, 0, sizeof(c));
    c.reg_bits = 32;
    c.val_bits = 32;
    c.reg_stride = 4;
    c.max_register = R_LIMIT;
    c.disable_locking = true;   /* the dw i2c config does this too */
    c.reg_read = fake_read;
    c.reg_write = fake_write;
    return c;
}

static int g_pass, g_total;

static void t(const char *name, int ok, const char *detail)
{
    g_total++;
    if (ok)
        g_pass++;
    lx_log("[regmaptest] ");
    lx_log(name);
    lx_log(ok ? ": PASS" : ": FAIL ");
    if (!ok && detail)
        lx_log(detail);
    lx_log("\n");
}

static void test_basic(void)
{
    struct fake_regs f;
    struct regmap_config c = cfg_base();
    struct regmap *m;
    unsigned int v = 0;
    int rc;

    memset(&f, 0, sizeof(f));
    m = regmap_init(NULL, NULL, &f, &c);
    if (IS_ERR(m)) {
        t("init", 0, "regmap_init failed");
        return;
    }
    t("init", 1, NULL);

    rc = regmap_write(m, 0x10, 0xdeadbeef);
    t("write", rc == 0 && f.val[4] == 0xdeadbeef && f.writes == 1, "rc/value");
    rc = regmap_read(m, 0x10, &v);
    t("read", rc == 0 && v == 0xdeadbeef, "rc/value");
    regmap_exit(m);
}

static void test_update_bits(void)
{
    struct fake_regs f;
    struct regmap_config c = cfg_base();
    struct regmap *m = regmap_init(NULL, NULL, &f, &c);
    bool change = false;
    unsigned int v = 0;
    int rc, writes;

    memset(&f, 0, sizeof(f));
    regmap_write(m, 0x10, 0x0f0f);
    writes = f.writes;

    rc = regmap_update_bits_check(m, 0x10, 0x00ff, 0x1234, &change);
    regmap_read(m, 0x10, &v);
    t("update_bits/value", rc == 0 && v == 0x0f34 && change, "rc/value/change");
    t("update_bits/wrote", f.writes == writes + 1, "write count");

    change = true;
    rc = regmap_update_bits_check(m, 0x10, 0x00ff, 0x0034, &change);
    t("update_bits/nochange", rc == 0 && !change, "rc/change");
    regmap_exit(m);
}

static void test_bulk(void)
{
    struct fake_regs f;
    struct regmap_config c = cfg_base();
    struct regmap *m;
    unsigned int wr[4] = { 0xa0, 0xa1, 0xa2, 0xa3 };
    unsigned int rd[4] = { 0 };
    int rc;

    memset(&f, 0, sizeof(f));
    m = regmap_init(NULL, NULL, &f, &c);
    rc = regmap_bulk_write(m, 0x20, wr, 4);
    t("bulk_write", rc == 0 && f.val[8] == 0xa0 && f.val[11] == 0xa3, "rc/values");
    rc = regmap_bulk_read(m, 0x20, rd, 4);
    t("bulk_read", rc == 0 && !memcmp(wr, rd, sizeof(wr)), "rc/values");
    regmap_exit(m);
}

static void test_bounds(void)
{
    struct fake_regs f;
    struct regmap_config c = cfg_base();
    struct regmap *m;
    unsigned int v;
    int rc;

    memset(&f, 0, sizeof(f));
    m = regmap_init(NULL, NULL, &f, &c);
    rc = regmap_write(m, R_LIMIT + 4, 1);
    t("bounds/over_max", rc == -EIO, "expected -EIO");
    rc = regmap_read(m, R_LIMIT + 4, &v);
    t("bounds/read_over_max", rc == -EIO, "expected -EIO");
    rc = regmap_write(m, 0x11, 1);
    t("bounds/unaligned", rc == -EINVAL, "expected -EINVAL");
    regmap_exit(m);
}

static void test_cache_one(enum regcache_type type, const char *name)
{
    struct fake_regs f;
    struct regmap_config c = cfg_base();
    struct regmap *m;
    unsigned int v = 0;
    char nm[48];
    int rc, synced;

    memset(&f, 0, sizeof(f));
    c.max_register = 0x4c;
    c.cache_type = type;
    c.reg_defaults = defaults;
    c.num_reg_defaults = ARRAY_SIZE(defaults);
    m = regmap_init(NULL, NULL, &f, &c);
    snprintf(nm, sizeof(nm), "cache/%s_init", name);
    if (IS_ERR(m)) {
        t(nm, 0, "regmap_init failed");
        return;
    }
    t(nm, 1, NULL);

    rc = regmap_read(m, 0x44, &v);
    snprintf(nm, sizeof(nm), "cache/%s_default_read", name);
    t(nm, rc == 0 && v == 0x22222222 && f.reads == 0, "rc/value/hw_reads");

    rc = regmap_write(m, 0x48, 0xabcdef01);
    regmap_read(m, 0x48, &v);
    snprintf(nm, sizeof(nm), "cache/%s_write_through", name);
    t(nm, rc == 0 && f.val[0x48 / 4] == 0xabcdef01 &&
          v == 0xabcdef01 && f.reads == 0, "rc/hw/cache");

    /* defaults are clean: a sync with no dirty flag must not touch hw */
    synced = f.writes;
    rc = regcache_sync(m);
    snprintf(nm, sizeof(nm), "cache/%s_clean_sync", name);
    t(nm, rc == 0 && f.writes == synced, "rc/write count");

    regcache_mark_dirty(m);
    rc = regcache_sync(m);
    snprintf(nm, sizeof(nm), "cache/%s_dirty_sync", name);
    t(nm, rc == 0 && f.writes > synced, "rc/write count");
    regcache_drop_region(m, 0, 0x4c);
    regmap_exit(m);
}

int kld_test_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    lx_log("[regmaptest] imported drivers/base/regmap core\n");
    test_basic();
    test_update_bits();
    test_bulk();
    test_bounds();
    test_cache_one(REGCACHE_FLAT, "flat");
    test_cache_one(REGCACHE_RBTREE, "rbtree");
    test_cache_one(REGCACHE_MAPLE, "maple");
    lx_log("[regmaptest] ");
    lx_log_u((unsigned long)g_pass);
    lx_log("/");
    lx_log_u((unsigned long)g_total);
    lx_log(g_pass == g_total ? " PASS\n" : " FAIL\n");
    return g_pass == g_total ? 0 : 1;
}

// end of file.
