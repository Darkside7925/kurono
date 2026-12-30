// skbtest: host-run test of the UNMODIFIED net/core/skbuff.c + gso.c/tso.c
// core that the e1000e container links (DDE stage 2).
//
// The page-fragment half (napi_alloc_skb) needs the broker page arena and is
// covered by the e1000e QEMU regression; everything reachable from a kmalloc
// head is exercised here, on plain Linux:
//
//   ./build/skbtest/kld-skbtest.elf
//   [skbtest] N/N PASS
//
//

#include <linux/kernel.h>
#include <linux/skbuff.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "kimpl/lx_kshim.h"

static int g_pass, g_total;

static void t(const char *name, int ok, const char *detail)
{
    g_total++;
    if (ok)
        g_pass++;
    lx_log("[skbtest] ");
    lx_log(name);
    lx_log(ok ? ": PASS" : ": FAIL ");
    if (!ok && detail)
        lx_log(detail);
    lx_log("\n");
}

static void test_basic(void)
{
    struct sk_buff *skb = alloc_skb(2000, GFP_KERNEL);
    unsigned char pattern[100];
    unsigned char got[100];
    void *p;

    if (!skb) {
        t("alloc", 0, "alloc_skb returned NULL");
        return;
    }
    t("alloc/head", skb_headroom(skb) == 0 && skb_tailroom(skb) > 0 &&
                    skb->len == 0 && skb->data_len == 0, "headroom/tailroom");

    skb_reserve(skb, 16);   /* alloc_skb leaves no headroom, like upstream */
    t("reserve", skb_headroom(skb) == 16 && skb_tailroom(skb) > 0, "headroom");

    for (int i = 0; i < 100; i++)
        pattern[i] = (unsigned char)(i * 7 + 1);
    p = skb_put(skb, 100);
    memcpy(p, pattern, sizeof(pattern));
    t("put", skb->len == 100 && skb_tailroom(skb) >= 0, "len/tailroom");

    memset(got, 0, sizeof(got));
    t("copy_bits", skb_copy_bits(skb, 0, got, 100) == 0 &&
                   !memcmp(got, pattern, 100), "roundtrip");

    skb_push(skb, 10);
    t("push", skb->len == 110, "len");
    skb_pull(skb, 10);
    t("pull", skb->len == 100, "len");
    kfree_skb(skb);
}

static void test_expand_trim_pad(void)
{
    struct sk_buff *skb = alloc_skb(256, GFP_KERNEL);
    unsigned char pattern[64], got[96];
    int before;

    if (!skb) {
        t("expand/alloc", 0, NULL);
        return;
    }
    for (int i = 0; i < 64; i++)
        pattern[i] = (unsigned char)(0xa0 + i);
    memcpy(skb_put(skb, 64), pattern, 64);
    before = skb_headroom(skb);

    t("expand", pskb_expand_head(skb, 48, 32, GFP_KERNEL) == 0 &&
                skb_headroom(skb) >= before + 48 &&
                skb_copy_bits(skb, 0, got, 64) == 0 &&
                !memcmp(got, pattern, 64), "rc/headroom/data");

    skb_trim(skb, 40);
    t("trim", skb->len == 40 && skb_copy_bits(skb, 0, got, 40) == 0 &&
              !memcmp(got, pattern, 40), "rc/data");

    /* skb_pad() only zeroes tailroom after ->len; it does not extend the
     * frame. skb_put_padto() is the extending variant. */
    t("pad", skb_pad(skb, 16) == 0 && skb->len == 40 &&
             skb_tailroom(skb) >= 16 &&
             skb_copy_bits(skb, 0, got, 40) == 0 &&
             !memcmp(got, pattern, 40), "rc/len/data");

    t("padto", skb_put_padto(skb, 56) == 0 && skb->len == 56 &&
               skb_copy_bits(skb, 40, got, 16) == 0 &&
               got[0] == 0 && got[15] == 0, "rc/len/zeros");

    skb_trim(skb, 100);   /* larger than len: upstream leaves it alone */
    t("trim_over", skb->len == 56, "len unchanged");
    kfree_skb(skb);
}

static void test_copy_clone(void)
{
    struct sk_buff *skb = alloc_skb(512, GFP_KERNEL);
    struct sk_buff *clone, *copy, *exp;
    unsigned char pattern[32], got[32];
    int i;

    if (!skb) {
        t("copy/alloc", 0, NULL);
        return;
    }
    for (i = 0; i < 32; i++)
        pattern[i] = (unsigned char)(0x30 + i * 3);
    memcpy(skb_put(skb, 32), pattern, 32);

    clone = skb_clone(skb, GFP_KERNEL);
    t("clone", clone && clone->len == 32 &&
               skb_copy_bits(clone, 0, got, 32) == 0 &&
               !memcmp(got, pattern, 32), "clone/data");

    copy = skb_copy(skb, GFP_KERNEL);
    t("copy", copy && copy->len == 32 && copy->head != skb->head &&
              skb_copy_bits(copy, 0, got, 32) == 0 &&
              !memcmp(got, pattern, 32), "copy/data");

    exp = skb_copy_expand(skb, 24, 24, GFP_KERNEL);
    t("copy_expand", exp && exp->len == 32 &&
                     skb_headroom(exp) >= skb_headroom(skb) + 24 &&
                     skb_copy_bits(exp, 0, got, 32) == 0 &&
                     !memcmp(got, pattern, 32), "copy/data/headroom");

    t("ensure_writable", skb_ensure_writable(skb, 32) == 0, "rc");

    kfree_skb(clone);
    kfree_skb(copy);
    kfree_skb(exp);
    kfree_skb(skb);
}

static void test_sgvec(void)
{
    struct sk_buff *skb = alloc_skb(1024, GFP_KERNEL);
    struct scatterlist sg[2];
    int n;

    if (!skb) {
        t("sgvec/alloc", 0, NULL);
        return;
    }
    memset(skb_put(skb, 300), 0x5a, 300);
    sg_init_table(sg, 2);
    n = skb_to_sgvec(skb, sg, 0, 300);
    t("sgvec", n >= 1 && sg[0].length >= 300, "count/length");
    kfree_skb(skb);
}

int kld_test_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    lx_log("[skbtest] imported net/core/skbuff.c core\n");
    test_basic();
    test_expand_trim_pad();
    test_copy_clone();
    test_sgvec();
    lx_log("[skbtest] ");
    lx_log_u((unsigned long)g_pass);
    lx_log("/");
    lx_log_u((unsigned long)g_total);
    lx_log(g_pass == g_total ? " PASS\n" : " FAIL\n");
    return g_pass == g_total ? 0 : 1;
}

// end of file.
