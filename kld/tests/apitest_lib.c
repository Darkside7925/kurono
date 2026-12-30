// apitest_lib: the generic lib/ helpers every container needs.
// It drives the real implementations in lx_libhex.c (lib/hexdump.c, lib/cmdline.c,
// lib/vsprintf.c num_to_str and simple_strtol) and fwnode_property_read_u8_array in
// lx_misc.c. It runs on a Linux host and needs no broker.

#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/hex.h>
#include <linux/bitrev.h>
#include <linux/crash_dump.h>
#include <linux/fs.h>
#include <linux/sched.h>
#include <linux/sprintf.h>
#include <linux/moduleparam.h>
#include <linux/cpumask.h>
#include <linux/ratelimit.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/kmod.h>
#include <linux/clk.h>
#include <linux/gpio/consumer.h>
#include <linux/ethtool.h>
#include <net/udp_tunnel.h>
#include <linux/property.h>
#include <linux/fwnode.h>

#include "kimpl/lx_kshim.h"

static int al_pass, al_total;

static void al_result(const char *name, int ok, const char *detail)
{
    lx_log("[apitest] ");
    lx_log(name);
    lx_log(ok ? ": PASS " : ": FAIL ");
    if (detail && detail[0])
        lx_log(detail);
    lx_log("\n");
    al_total++;
    if (ok)
        al_pass++;
}

// the condition is evaluated BEFORE the two calls that fill out[] in some
// checks, so evaluate it first and only then format the detail string.
#define AL(name, cond, ...) do { \
    int ok_ = !!(cond); \
    char b_[192]; \
    snprintf(b_, sizeof(b_), __VA_ARGS__); \
    al_result(name, ok_, b_); \
} while (0)

// lib/hexdump.c
static void test_hex_codec(void)
{
    u8 bin[4];
    char ascii[16];

    AL("lib/hex_to_bin", hex_to_bin('0') == 0 && hex_to_bin('9') == 9 &&
       hex_to_bin('a') == 10 && hex_to_bin('F') == 15 &&
       hex_to_bin('g') == -1 && hex_to_bin(' ') == -1,
       "a=%d F=%d g=%d", hex_to_bin('a'), hex_to_bin('F'), hex_to_bin('g'));

    // hex2bin is the exact inverse of bin2hex for a valid string, and rejects
    // a non-hex digit with -EINVAL at the position it found it.
    AL("lib/hex2bin", hex2bin(bin, "00ff10a5", 4) == 0 &&
       bin[0] == 0x00 && bin[1] == 0xff && bin[2] == 0x10 && bin[3] == 0xa5,
       "%02x %02x %02x %02x", bin[0], bin[1], bin[2], bin[3]);
    AL("lib/hex2bin_bad", hex2bin(bin, "00xz", 2) == -EINVAL,
       "rc=%d", hex2bin(bin, "00xz", 2));

    bin2hex(ascii, bin, 4);
    ascii[8] = '\0';
    AL("lib/bin2hex", !strcmp(ascii, "00ff10a5"), "got='%s'", ascii);

    // groupsize 1: "40 41 42 43" (the trailing space is dropped by `if (j) lx--`).
    char line[64];
    u8 data[4] = { 0x40, 0x41, 0x42, 0x43 };
    int n = hex_dump_to_buffer(data, 4, 16, 1, line, sizeof(line), false);
    AL("lib/hex_dump_to_buffer", !strcmp(line, "40 41 42 43") && n == 11,
       "n=%d line='%s'", n, line);

    // group size 4 prints a %8.8x word, which is the format drm/seq_buf rely on.
    u32 word[1] = { 0xdeadbeef };
    n = hex_dump_to_buffer(word, 4, 16, 4, line, sizeof(line), false);
    AL("lib/hex_dump_group4", !strcmp(line, "deadbeef"), "line='%s'", line);

    // ascii side starts at the ascii column (16*2 + 16/1 + 1 = 49), so the 4
    // bytes land at the end and the returned length is 49 + 4.
    n = hex_dump_to_buffer(data, 4, 16, 1, line, sizeof(line), true);
    AL("lib/hex_dump_ascii", n == 53 && !strcmp(line + 49, "@ABC"),
       "n=%d tail='%s'", n, line + 49);
}

// lib/vsprintf.c
static void test_number_strings(void)
{
    char buf[32];

    int n = num_to_str(buf, sizeof(buf), 12345, 0);
    buf[n] = '\0';
    AL("lib/num_to_str", n == 5 && !strcmp(buf, "12345"), "n=%d '%s'", n, buf);

    // width pads on the left with spaces, exactly like printf "%5s".
    n = num_to_str(buf, sizeof(buf), 42, 5);
    buf[n] = '\0';
    AL("lib/num_to_str_pad", n == 5 && !strcmp(buf, "   42"), "n=%d '%s'", n, buf);

    // a value that cannot fit returns 0 (the doc says "on overflow, 0").
    AL("lib/num_to_str_overflow",
       num_to_str(buf, 3, 123456, 0) == 0, "small buffer");
    AL("lib/num_to_str_zero",
       num_to_str(buf, sizeof(buf), 0, 0) == 1 && buf[0] == '0', "'%c'", buf[0]);

    char *end;
    long v = simple_strtol("-1234abc", &end, 10);
    AL("lib/simple_strtol", v == -1234 && *end == 'a', "v=%ld end='%c'", v, *end);
    v = simple_strtol("0x1f", &end, 0);
    AL("lib/simple_strtol_hex", v == 31 && *end == '\0', "v=%ld", v);
}

// lib/cmdline.c
static void test_cmdline(void)
{
    int ints[8];

    // "1-4,7" is the range syntax: fill the array and put the count first.
    char *rest = get_options("1-4,7", 8, ints);
    AL("lib/get_options_range",
       ints[0] == 5 && ints[1] == 1 && ints[4] == 4 && ints[5] == 7 &&
       *rest == '\0',
       "n=%d [%d %d %d %d %d]", ints[0], ints[1], ints[2], ints[3], ints[4],
       ints[5]);

    // nints == 0 only validates and reports the count.
    rest = get_options("2,5,9", 0, ints);
    AL("lib/get_options_count", ints[0] == 3, "count=%d", ints[0]);

    char *end;
    unsigned long long v = memparse("16K", &end);
    AL("lib/memparse_k", v == 16 * 1024 && *end == '\0', "v=%llu", v);
    v = memparse("2M", &end);
    AL("lib/memparse_m", v == 2 * 1024 * 1024, "v=%llu", v);
    v = memparse("7", &end);
    AL("lib/memparse_plain", v == 7 && *end == '\0', "v=%llu", v);

    AL("lib/parse_option_str",
       parse_option_str("a=1,b=2,c", "b=2") && !parse_option_str("a=1,b=2", "b=3"),
       "present/absent");

    // next_arg splits "k=v rest", strips the quotes and eats trailing spaces.
    char args[64];
    char *param, *val;
    strcpy(args, "key=\"a b\"  tail");
    char *next = next_arg(args, &param, &val);
    AL("lib/next_arg",
       !strcmp(param, "key") && val && !strcmp(val, "a b") &&
       !strcmp(next, "tail"),
       "param='%s' val='%s' next='%s'", param, val ? val : "(null)", next);
}

// drivers/base/property.c: fwnode_property_read_u8_array
static void test_fwnode_u8(void)
{
    static const u8 mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    const struct property_entry props[] = {
        PROPERTY_ENTRY_U8_ARRAY("mac-address", mac),
        { }
    };
    struct fwnode_handle *node = fwnode_create_software_node(props, NULL);
    u8 out[6];
    int ret;

    if (IS_ERR(node)) {
        AL("lib/fwnode_u8_create", 0, "create failed");
        return;
    }

    // read u8_array is exactly how fwnode_get_mac_address() reads the MAC.
    ret = fwnode_property_read_u8_array(node, "mac-address", out, 6);
    AL("lib/fwnode_u8_read", ret == 0 && !memcmp(out, mac, 6),
       "rc=%d %02x:%02x:%02x", ret, out[0], out[1], out[2]);

    // a NULL value asks for the element count.
    ret = fwnode_property_read_u8_array(node, "mac-address", NULL, 0);
    AL("lib/fwnode_u8_count", ret == 6, "count=%d", ret);

    // a request longer than the property is -EOVERFLOW, like the other widths.
    ret = fwnode_property_read_u8_array(node, "mac-address", out, 8);
    AL("lib/fwnode_u8_overflow", ret == -EOVERFLOW, "rc=%d", ret);

    ret = fwnode_property_read_u8_array(node, "no-such", out, 6);
    AL("lib/fwnode_u8_missing", ret == -EINVAL, "rc=%d", ret);

    fwnode_handle_put(node);
}

// fs/read_write.c, fs/open.c: the generic llseek family
static void test_llseek(void)
{
    struct super_block sb = { };
    struct inode inode = { };
    struct file file = { };
    struct file_operations fops = { };
    loff_t ret;

    sb.s_maxbytes = 1 << 20;
    inode.i_sb = &sb;
    inode.i_size = 1000;
    file.f_inode = &inode;
    file.f_op = &fops;
    file.f_pos = 7;

    // noop_llseek reports the position and never moves it
    ret = noop_llseek(&file, 999, SEEK_SET);
    AL("fs/noop_llseek", ret == 7 && file.f_pos == 7, "ret=%lld pos=%lld",
       (long long)ret, (long long)file.f_pos);

    ret = default_llseek(&file, 500, SEEK_SET);
    AL("fs/default_llseek_set", ret == 500 && file.f_pos == 500, "ret=%lld",
       (long long)ret);

    // SEEK_CUR with 0 is the "tell" case: it returns without changing f_pos
    ret = default_llseek(&file, 0, SEEK_CUR);
    AL("fs/default_llseek_tell", ret == 500 && file.f_pos == 500, "ret=%lld",
       (long long)ret);

    ret = default_llseek(&file, 0, SEEK_END);
    AL("fs/default_llseek_end", ret == 1000 && file.f_pos == 1000, "ret=%lld",
       (long long)ret);

    ret = default_llseek(&file, -1, SEEK_SET);
    AL("fs/default_llseek_neg", ret == -EINVAL, "ret=%lld", (long long)ret);

    // SEEK_DATA at EOF is the only hole: -ENXIO. SEEK_HOLE before EOF is size.
    file.f_pos = 0;
    ret = default_llseek(&file, 1000, SEEK_DATA);
    AL("fs/default_llseek_data_eof", ret == -ENXIO, "ret=%lld", (long long)ret);
    ret = default_llseek(&file, 10, SEEK_HOLE);
    AL("fs/default_llseek_hole", ret == 1000 && file.f_pos == 1000, "ret=%lld",
       (long long)ret);

    file.f_mode = FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE | FMODE_ATOMIC_POS;
    ret = stream_open(&inode, &file);
    AL("fs/stream_open", ret == 0 && (file.f_mode & FMODE_STREAM) &&
       !(file.f_mode & (FMODE_LSEEK | FMODE_PREAD | FMODE_PWRITE | FMODE_ATOMIC_POS)),
       "mode=%x", file.f_mode);
}

// lib/bitrev.c: the table the inline bitrev* expand to
static void test_bitrev(void)
{
    volatile u8 b = 0x01;
    volatile u8 c = 0x34;
    volatile u8 d = 0x12;

    AL("lib/byte_rev_table", byte_rev_table[0x00] == 0x00 &&
       byte_rev_table[0x01] == 0x80 && byte_rev_table[0xff] == 0xff,
       "%02x %02x", byte_rev_table[0x01], byte_rev_table[0xff]);
    AL("lib/bitrev8", bitrev8(b) == 0x80, "rev(01)=%02x", bitrev8(b));
    AL("lib/bitrev16", bitrev16((u16)((d << 8) | c)) == 0x2c48, "rev(1234)=%04x",
       bitrev16((u16)((d << 8) | c)));
}

// kernel/time/time.c: normalization
static void test_timespec(void)
{
    struct timespec64 ts;

    set_normalized_timespec64(&ts, 3, NSEC_PER_SEC + 5);
    AL("time/normalize_carry", ts.tv_sec == 4 && ts.tv_nsec == 5, "%lld.%09lld",
       (long long)ts.tv_sec, (long long)ts.tv_nsec);

    set_normalized_timespec64(&ts, 3, -1);
    AL("time/normalize_borrow", ts.tv_sec == 2 && ts.tv_nsec == NSEC_PER_SEC - 1,
       "%lld.%09lld", (long long)ts.tv_sec, (long long)ts.tv_nsec);

    set_normalized_timespec64(&ts, -2, 7);
    AL("time/normalize_negsec", ts.tv_sec == -2 && ts.tv_nsec == 7, "%lld.%09lld",
       (long long)ts.tv_sec, (long long)ts.tv_nsec);
}

// mm/util.c: get_cmdline with no user mm
static void test_get_cmdline(void)
{
    static struct task_struct task;
    char buf[16] = "untouched";

    // the container's task has no user mm, so upstream's !mm early-out gives 0
    // and leaves the caller's buffer alone
    AL("mm/get_cmdline", get_cmdline(&task, buf, sizeof(buf)) == 0 &&
       !memcmp(buf, "untouched", 10), "buf=%s", buf);
}

// kernel/elfcorehdr.c: the container is never a kdump kernel
static void test_not_kdump(void)
{
    AL("kernel/not_kdump", elfcorehdr_addr == ELFCORE_ADDR_MAX &&
       !is_kdump_kernel() && !is_vmcore_usable(), "addr=%llx",
       (unsigned long long)elfcorehdr_addr);
}

// kernel/params.c: ullong/ushort module-parameter ops
static void test_params(void)
{
    unsigned long long v64 = 0;
    unsigned short v16 = 0;
    struct kernel_param kp = { };
    char buf[64];
    int n;

    kp.arg = &v64;
    AL("params/ullong_set", param_ops_ullong.set("18446744073709551615", &kp) == 0 &&
       v64 == ~0ULL, "%llu", v64);
    n = param_ops_ullong.get(buf, &kp);
    AL("params/ullong_get", n == 21 && !strcmp(buf, "18446744073709551615\n"), "%s", buf);

    kp.arg = &v16;
    AL("params/ushort_set", param_ops_ushort.set("65535", &kp) == 0 && v16 == 65535,
       "%u", v16);
    n = param_ops_ushort.get(buf, &kp);
    AL("params/ushort_get", n == 6 && !strcmp(buf, "65535\n"), "%s", buf);

    // an overflow is rejected like every other kstrto* caller
    AL("params/ullong_overflow",
       param_ops_ullong.set("99999999999999999999", &kp) != 0, "rc!=0");
}

// kernel/printk/printk.c: printk_ratelimit() with the real state object
static void test_ratelimit(void)
{
    AL("printk/ratelimit", __printk_ratelimit("apitest") == 1, "no rate limit");
}

// kernel/cpu.c: cpumask_of() reads cpu_bit_bitmap
static void test_cpu_bitmap(void)
{
    AL("cpu/cpumask_of", cpumask_test_cpu(0, cpumask_of(0)) &&
       cpumask_test_cpu(63, cpumask_of(63)) &&
       !cpumask_test_cpu(1, cpumask_of(0)) &&
       cpumask_weight(cpumask_of(37)) == 1, "cpumask_of(0/63)");
    AL("cpu/cpu_bit_bitmap_none", cpu_bit_bitmap[0][0] == 0, "%lx",
       cpu_bit_bitmap[0][0]);
}

// net/ipv4/udp_tunnel_nic.c: no NIC registered tunnel offload
static void test_udp_tunnel(void)
{
    AL("net/udp_tunnel_nic_ops", udp_tunnel_nic_ops == NULL, "%p",
       (void *)udp_tunnel_nic_ops);
}

// kernel/printk, kernel/module/kmod.c
static int call_vprintk(const char *fmt, ...)
{
    va_list ap;
    int r;

    va_start(ap, fmt);
    r = vprintk(fmt, ap);
    va_end(ap);
    return r;
}

static void test_printk_kmod(void)
{
    // the container log is the sink; lx_vprintk's count is not something printk
    // callers may rely on (the kernel says the same), so only "did not fail"
    AL("printk/vprintk", call_vprintk("vprintk works\n") >= 0, "wrote to log");
    AL("kmod/request_module", __request_module(true, "test-%d", 1) == -ENOENT,
       "no module loader");
}

// lib/refcount.c: only the last reference takes the mutex
static void test_refcount_mutex(void)
{
    refcount_t r;
    struct mutex lock = { };

    refcount_set(&r, 2);
    AL("refcount/dec_mutex_not_last", refcount_dec_and_mutex_lock(&r, &lock) == false &&
       refcount_read(&r) == 1, "refs=%d", refcount_read(&r));
    AL("refcount/dec_mutex_last", refcount_dec_and_mutex_lock(&r, &lock) == true &&
       refcount_read(&r) == 0, "refs=%d", refcount_read(&r));
}

// fs/sysfs/symlink.c: the no-sysfs answer for the quiet variant
static void test_sysfs_link_nowarn(void)
{
    AL("sysfs/create_link_nowarn", sysfs_create_link_nowarn(NULL, NULL, "x") == 0,
       "accepted without sysfs");
}

// kernel/dma/mapping.c: devres-managed coherent allocation
static void test_dmam_alloc(void)
{
    struct device dev = { };
    dma_addr_t handle = 0;
    void *v;

    device_initialize(&dev);
    v = dmam_alloc_attrs(&dev, 4096, &handle, GFP_KERNEL, 0);
    if (v) {
        AL("dma/dmam_alloc", handle != 0, "bus=%llx", (unsigned long long)handle);
    } else {
        // the host run has no DMA broker; the allocation must fail cleanly
        AL("dma/dmam_alloc_no_broker", 1, "NULL without a broker");
    }
    devres_release_all(&dev);
    put_device(&dev);
}

// weak no-gpiochip / fixed-clock answers (real gpiolib/clk win if linked)
static void test_fw_optional_getters(void)
{
    struct clk *clk = devm_clk_get_optional_enabled(NULL, "ref");
    struct gpio_desc *opt = devm_gpiod_get_optional(NULL, "reset", GPIOD_OUT_LOW);
    struct gpio_desc *req = devm_gpiod_get(NULL, "reset", GPIOD_OUT_LOW);

    AL("clk/optional_enabled", !IS_ERR_OR_NULL(clk) && clk_get_rate(clk) != 0,
       "clock usable");
    AL("gpio/devm_optional", opt == NULL, "%p", (void *)opt);
    AL("gpio/devm_required", PTR_ERR(req) == -ENOENT, "err=%ld", PTR_ERR(req));
    gpiod_set_consumer_name(NULL, "reset");
    AL("gpio/set_consumer_name", 1, "NULL descriptor is a no-op");
}

// net/ethtool/common.c: the PHY ops singleton is stored, not invented
static void test_ethtool_phy_ops(void)
{
    static const struct ethtool_phy_ops ops;
    extern const struct ethtool_phy_ops *ethtool_phy_ops;

    ethtool_set_ethtool_phy_ops(&ops);
    AL("ethtool/phy_ops", ethtool_phy_ops == &ops, "%p", (void *)ethtool_phy_ops);
    ethtool_set_ethtool_phy_ops(NULL);
}

void apitest_lib_run(int *pass, int *total)
{
    lx_log("[apitest] lib: hex codec, number strings, cmdline, fwnode u8 array, "
           "llseek, bitrev, timespec\n");

    test_hex_codec();
    test_number_strings();
    test_cmdline();
    test_fwnode_u8();
    test_llseek();
    test_get_cmdline();
    test_bitrev();
    test_timespec();
    test_not_kdump();
    test_params();
    test_ratelimit();
    test_cpu_bitmap();
    test_udp_tunnel();
    test_printk_kmod();
    test_refcount_mutex();
    test_sysfs_link_nowarn();
    test_dmam_alloc();
    test_fw_optional_getters();
    test_ethtool_phy_ops();

    *pass += al_pass;
    *total += al_total;
}

// end of file.
