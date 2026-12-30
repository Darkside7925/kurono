// kdrmtest: host-run tests for the drm shim pieces (ww_mutex wait/die and
// shmem_read_folio_gfp page references).

#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/fs.h>
#include <linux/pagemap.h>
#include <linux/shmem_fs.h>
#include <linux/ww_mutex.h>
#include <linux/mutex.h>
#include <linux/slab.h>

#include "kimpl/lx_kshim.h"

static int g_pass, g_total;

static void t(const char *name, int ok, const char *detail)
{
    g_total++;
    if (ok)
        g_pass++;
    lx_log("[kdrmtest] ");
    lx_log(name);
    lx_log(ok ? ": PASS " : ": FAIL ");
    if (!ok && detail)
        lx_log(detail);
    lx_log("\n");
}

// two contexts lock in opposite order: the younger one must get -EDEADLK and
// back off instead of waiting for the older one forever.
static struct ww_mutex g_ww_a, g_ww_b;
static struct ww_acquire_ctx g_ww_new;
static volatile int g_ww_ret, g_ww_done;
static int ww_younger_thread(void *arg)
{
    (void)arg;
    g_ww_ret = ww_mutex_lock(&g_ww_a, &g_ww_new);
    __atomic_store_n(&g_ww_done, 1, __ATOMIC_RELEASE);
    return 0;
}
static void test_ww_mutex(void)
{
    mutex_init(&g_ww_a.base);
    mutex_init(&g_ww_b.base);
    g_ww_a.ctx = NULL;
    g_ww_b.ctx = NULL;
    struct ww_acquire_ctx old = { .stamp = 1, .acquired = 0 };
    struct ww_acquire_ctx young = { .stamp = 2, .acquired = 0 };
    g_ww_new = young;
    g_ww_new.acquired = 0;
    g_ww_ret = -9999;
    g_ww_done = 0;
    ww_mutex_lock(&g_ww_a, &old);
    ww_mutex_lock(&g_ww_b, &g_ww_new);
    lx_task_spawn("ww-die", ww_younger_thread, NULL);
    unsigned long long end = lx_uptime_ns() + 500000000ull;
    while (!__atomic_load_n(&g_ww_done, __ATOMIC_ACQUIRE) && lx_uptime_ns() < end)
        lx_time_sleep_ns(1000000ull);
    int ok = __atomic_load_n(&g_ww_done, __ATOMIC_ACQUIRE) && g_ww_ret == -EDEADLK;
    if (ok) {
        ww_mutex_unlock(&g_ww_b);   // the younger context backs off
        int r2 = ww_mutex_lock(&g_ww_b, &old);
        if (r2 != 0)
            ok = 0;
        else
            ww_mutex_unlock(&g_ww_b);
        ww_mutex_unlock(&g_ww_a);
    }
    t("ww_mutex wait-die returns -EDEADLK", ok, "younger lock did not back off");
}

// every caller of shmem_read_folio_gfp takes a reference; the cache keeps one
// more. after two caller puts the page count must still be 1.
static void test_shmem_folio_ref(void)
{
    struct file *f = shmem_file_setup("kdrmtest", 4096, 0);
    if (IS_ERR(f)) {
        t("shmem_read_folio_gfp references", 0, "shmem_file_setup failed");
        return;
    }
    struct address_space *m = f->f_mapping;
    struct folio *f1 = shmem_read_folio_gfp(m, 0, GFP_KERNEL);
    struct folio *f2 = shmem_read_folio_gfp(m, 0, GFP_KERNEL);
    if (IS_ERR(f1) || IS_ERR(f2)) {
        t("shmem_read_folio_gfp references", 0, "folio read failed");
        fput(f);
        return;
    }
    struct page *p = &f1->page;
    int c_after_reads = page_ref_count(p);
    folio_put(f1);
    int c_after_one = page_ref_count(p);
    folio_put(f2);
    int c_after_two = page_ref_count(p);
    lx_log("[kdrmtest] shmem refs ");
    lx_log_u((unsigned long)c_after_reads); lx_log(" ");
    lx_log_u((unsigned long)c_after_one); lx_log(" ");
    lx_log_u((unsigned long)c_after_two); lx_log("\n");
    int ok = c_after_reads == 3 && c_after_one == 2 && c_after_two == 1;
    t("shmem_read_folio_gfp references", ok,
      "two caller puts freed the cached page");
    fput(f);
}

int kld_test_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    lx_log("[kdrmtest] lx_emul drm shim tests\n");
    test_ww_mutex();
    test_shmem_folio_ref();
    lx_log("[kdrmtest] ");
    lx_log_u((unsigned long)g_pass);
    lx_log("/");
    lx_log_u((unsigned long)g_total);
    lx_log(g_pass == g_total ? " PASS\n" : " FAIL\n");
    return g_pass == g_total ? 0 : 1;
}

// end of file.
