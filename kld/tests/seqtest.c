// seqtest: host-run test of the UNMODIFIED fs/seq_file.c core that the
// i2chid/hidsim containers link (DDE stage 4a).
//
// No device and no broker are needed: `make driver=seqtest` produces a static
// ELF that runs on Linux and drives the real seq_open/seq_read/seq_lseek/
// seq_release, single_open, seq_printf/seq_puts/seq_putc/seq_write,
// seq_put_decimal_ull and seq_hex_dump against the container's bottom layer
// (lx_seqbase.c's iov_iter copy and num_to_str, lib/hexdump.c's
// hex_dump_to_buffer).
//
//   ./build/seqtest/kld-seqtest.elf
//   [seqtest] N/N PASS
//
// The file object is a plain stack struct file, exactly what a ->open() would
// pass to seq_open(); seq_read copies through copy_to_iter, which in the
// container is the shim's direct copy.

#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

#include "kimpl/lx_kshim.h"

static int g_pass, g_total;

static void t(const char *name, int ok, const char *detail)
{
    g_total++;
    if (ok)
        g_pass++;
    lx_log("[seqtest] ");
    lx_log(name);
    lx_log(ok ? ": PASS" : ": FAIL ");
    if (!ok)
        lx_log(detail ? detail : "");
    lx_log("\n");
}

// a three-record sequence
struct rec {
    const char *name;
    int id;
};

static const struct rec recs[] = {
    { "alpha", 1 },
    { "beta",  2 },
    { "gamma", 3 },
};

static void *rec_start(struct seq_file *m, loff_t *pos)
{
    (void)m;
    if (*pos >= (loff_t)ARRAY_SIZE(recs))
        return NULL;
    return (void *)&recs[*pos];
}

static void *rec_next(struct seq_file *m, void *v, loff_t *pos)
{
    (void)m;
    (void)v;
    ++*pos;
    return *pos >= (loff_t)ARRAY_SIZE(recs) ? NULL : (void *)&recs[*pos];
}

static void rec_stop(struct seq_file *m, void *v)
{
    (void)m;
    (void)v;
}

static int rec_show(struct seq_file *m, void *v)
{
    const struct rec *r = v;

    seq_printf(m, "%s=%d\n", r->name, r->id);
    return 0;
}

static const struct seq_operations rec_ops = {
    .start = rec_start,
    .next  = rec_next,
    .stop  = rec_stop,
    .show  = rec_show,
};

// read the whole file from offset 0 into @out; returns bytes (NUL-terminated).
static int read_all(struct file *f, char *out, size_t cap)
{
    loff_t pos = 0;
    ssize_t n;
    size_t total = 0;

    while (total + 1 < cap) {
        n = seq_read(f, (char __user *)(out + total), cap - total - 1, &pos);
        if (n <= 0)
            break;
        total += n;
    }
    out[total] = '\0';
    return (int)total;
}

// tests
static void test_sequence(void)
{
    struct file f;
    struct seq_file *m;
    char buf[256];
    loff_t pos = 0;
    ssize_t n;

    memset(&f, 0, sizeof(f));
    t("seq_open", seq_open(&f, &rec_ops) == 0, "seq_open failed");
    m = f.private_data;
    t("seq_open allocates", m != NULL, "no private_data");

    n = seq_read(&f, (char __user *)buf, sizeof(buf) - 1, &pos);
    if (n > 0)
        buf[n] = '\0';
    t("seq_read content",
      n > 0 && strcmp(buf, "alpha=1\nbeta=2\ngamma=3\n") == 0,
      n > 0 ? buf : "no data");
    t("seq_read position", pos == 23, "ki_pos not advanced");

    n = seq_read(&f, (char __user *)buf, sizeof(buf) - 1, &pos);
    t("seq_read EOF", n == 0, "second read not EOF");

    t("seq_lseek rewind", seq_lseek(&f, 0, SEEK_SET) == 0, "lseek failed");
    t("seq_read after rewind",
      read_all(&f, buf, sizeof(buf)) == 23 &&
      strcmp(buf, "alpha=1\nbeta=2\ngamma=3\n") == 0,
      "rewound read differs");

    t("seq_release", seq_release(NULL, &f) == 0, "release failed");
}

// one record that uses the non-printf writers
static int misc_show(struct seq_file *m, void *v)
{
    (void)v;

    seq_puts(m, "hello ");
    seq_putc(m, 'A');
    seq_write(m, "BC", 2);
    seq_put_decimal_ull(m, " ", 42);
    seq_putc(m, '\n');
    return 0;
}

static void test_single_open(void)
{
    struct file f;
    char buf[128];

    memset(&f, 0, sizeof(f));
    t("single_open", single_open(&f, misc_show, NULL) == 0,
      "single_open failed");
    t("single_open content",
      read_all(&f, buf, sizeof(buf)) == 13 && strcmp(buf, "hello ABC 42\n") == 0,
      buf);
    t("single_release", single_release(NULL, &f) == 0, "release failed");
}

// seq_hex_dump goes through lib/hexdump.c's hex_dump_to_buffer
static int hex_show(struct seq_file *m, void *v)
{
    static const unsigned char data[] = { 0xde, 0xad, 0xbe, 0xef };

    (void)v;
    seq_hex_dump(m, "", DUMP_PREFIX_NONE, 16, 1, data, sizeof(data), false);
    return 0;
}

static void test_hex_dump(void)
{
    struct file f;
    char buf[128];

    memset(&f, 0, sizeof(f));
    t("single_open hex", single_open(&f, hex_show, NULL) == 0, "open failed");
    read_all(&f, buf, sizeof(buf));
    t("seq_hex_dump", strcmp(buf, "de ad be ef\n") == 0, buf);
    single_release(NULL, &f);
}

// fs/open.c's file_path() is a d_path() wrapper. The synthetic-filesystem
// early return (a dentry with d_dname) is the branch a driver's /proc entry
// takes, so it needs no fs_struct/root mount and is exactly what a container
// can prove: the returned pointer must be the d_dname result inside the
// caller's buffer.
static char *lx_dname(const struct dentry *dentry, char *buf, int buflen)
{
    (void)dentry;
    if (buflen < 6)
        return buf + buflen;
    memcpy(buf + buflen - 6, "dtest", 6);
    return buf + buflen - 6;
}

static const struct dentry_operations lx_dname_ops = {
    .d_dname = lx_dname,
};

static void test_file_path(void)
{
    struct file f;
    struct dentry d;
    struct vfsmount m;
    char buf[64], *p;

    memset(&f, 0, sizeof(f));
    memset(&d, 0, sizeof(d));
    memset(&m, 0, sizeof(m));
    d.d_op = &lx_dname_ops;
    f.f_path.dentry = &d;
    f.f_path.mnt = &m;
    p = file_path(&f, buf, sizeof(buf));
    t("fs/file_path", p && strcmp(p, "dtest") == 0, p ? p : "null");
    t("fs/file_path null", file_path(NULL, buf, sizeof(buf)) == NULL,
      "NULL file -> NULL");
}

int kld_test_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    lx_log("[seqtest] imported fs/seq_file.c\n");
    test_sequence();
    test_single_open();
    test_hex_dump();
    test_file_path();
    lx_log("[seqtest] ");
    lx_log_u((unsigned long)g_pass);
    lx_log("/");
    lx_log_u((unsigned long)g_total);
    lx_log(g_pass == g_total ? " PASS\n" : " FAIL\n");
    return g_pass == g_total ? 0 : 1;
}

// end of file.
