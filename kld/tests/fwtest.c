// fwtest: host-run test of the UNMODIFIED drivers/base/firmware_loader/main.c
// that the Wi-Fi containers link (DDE stage 4b).
//
// No device and no broker: `make driver=fwtest` produces a static ELF that runs
// on Linux and drives the real loader end to end against a file it creates where
// the container resolves /lib/firmware (on the host that is the host's own
// /lib/firmware, the same plain read lx_fwbase.c performs in the container).
//
//   ./build/fwtest/kld-fwtest.elf
//   [fwtest] N/N PASS
//
// Covers: a successful request_firmware (content + size + release), the
// fw_path search actually finding the file under /lib/firmware, -ENOENT for a
// missing name, the ".." rejection, request_firmware_nowait's worker +
// continuation on system_wq, and kernel_read_file_from_path_initns directly
// (whole read, offset read, -ENOENT). Every wait is bounded. The test file is
// removed on the way out.

#include <linux/kernel.h>
#include <linux/firmware.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/kernel_read_file.h>

#include "kimpl/lx_kshim.h"

#define FW_PATH "/lib/firmware/lx_fwtest.bin"
#define FW_NAME "lx_fwtest.bin"

static const char g_payload[] = "KURONO-FIRMWARE-LOADER-TEST\n";
static const size_t g_len = sizeof(g_payload) - 1;   // without the NUL

static int g_pass, g_total;

static void t(const char *name, int ok, const char *detail)
{
    g_total++;
    if (ok)
        g_pass++;
    lx_log("[fwtest] ");
    lx_log(name);
    lx_log(ok ? ": PASS" : ": FAIL ");
    if (!ok && detail)
        lx_log(detail);
    lx_log("\n");
}

// a successful request_firmware through the real fw_path search
static void test_request(void)
{
    const struct firmware *fw = NULL;
    int rc = request_firmware(&fw, FW_NAME, NULL);

    t("request/rc", rc == 0, rc == -ENOENT ? "got -ENOENT (file not found)"
                                           : "request_firmware failed");
    if (rc == 0) {
        t("request/size", fw && fw->size == g_len, "wrong size");
        t("request/data",
          fw && fw->data && memcmp(fw->data, g_payload, g_len) == 0,
          "wrong content");
    } else {
        t("request/size", 0, "no firmware");
        t("request/data", 0, "no firmware");
    }
    release_firmware(fw);
    // release must be NULL-safe (drivers call it on an error path).
    release_firmware(NULL);
    t("release/null_safe", 1, NULL);
}

static void test_missing(void)
{
    const struct firmware *fw = NULL;
    int rc = request_firmware(&fw, "lx_fwtest_absent.bin", NULL);

    t("missing/enoent", rc == -ENOENT, "expected -ENOENT");
    release_firmware(fw);
}

static void test_dotdot(void)
{
    const struct firmware *fw = NULL;
    int rc = request_firmware(&fw, "../lx_fwtest.bin", NULL);

    t("dotdot/einval", rc == -EINVAL, "expected -EINVAL");
    release_firmware(fw);
}

// request_firmware_nowait: the continuation runs on system_wq
static volatile int g_nowait_done;
static volatile int g_nowait_ok;
static volatile size_t g_nowait_size;

static void nowait_cont(const struct firmware *fw, void *context)
{
    (void)context;
    g_nowait_size = fw ? fw->size : 0;
    g_nowait_ok = fw && fw->data && fw->size == g_len &&
                  memcmp(fw->data, g_payload, g_len) == 0;
    __atomic_store_n(&g_nowait_done, 1, __ATOMIC_RELEASE);
    release_firmware(fw);
}

static int wait_flag(volatile int *flag, unsigned long long timeout_ns)
{
    unsigned long long end = lx_uptime_ns() + timeout_ns;

    while (lx_uptime_ns() < end) {
        if (__atomic_load_n(flag, __ATOMIC_ACQUIRE))
            return 1;
        lx_time_sleep_ns(1000000ull);
    }
    return __atomic_load_n(flag, __ATOMIC_ACQUIRE);
}

static void test_nowait(void)
{
    int rc = request_firmware_nowait(NULL, false, FW_NAME, NULL, GFP_KERNEL,
                                     NULL, nowait_cont);

    t("nowait/queued", rc == 0, "request_firmware_nowait failed");
    t("nowait/done", wait_flag(&g_nowait_done, 2000000000ull),
      "continuation never ran");
    t("nowait/content", g_nowait_ok && g_nowait_size == g_len, "wrong firmware");
}

// the bottom read itself: whole, offset, and error paths
static void test_read_file(void)
{
    void *buf = NULL;
    size_t fsz = 0;
    ssize_t n = kernel_read_file_from_path_initns(FW_PATH, 0, &buf,
                                                  0x7fffffff, &fsz,
                                                  READING_FIRMWARE);

    t("read/whole_rc", n == (ssize_t)g_len, "wrong byte count");
    t("read/whole_size", fsz == g_len, "wrong file_size");
    t("read/whole_data",
      n == (ssize_t)g_len && buf && memcmp(buf, g_payload, g_len) == 0,
      "wrong content");
    kfree(buf);

    // an offset read fills the caller's buffer and reports the WHOLE file size.
    buf = kmalloc(g_len, GFP_KERNEL);
    fsz = 0;
    n = kernel_read_file_from_path_initns(FW_PATH, 3, &buf, g_len - 3, &fsz,
                                          READING_FIRMWARE);
    t("read/offset_rc", n == (ssize_t)(g_len - 3), "wrong offset byte count");
    t("read/offset_size", fsz == g_len, "offset: file_size should be whole");
    t("read/offset_data",
      buf && memcmp(buf, g_payload + 3, g_len - 3) == 0, "wrong offset content");
    kfree(buf);

    buf = NULL;
    fsz = 0;
    n = kernel_read_file_from_path_initns("/lib/firmware/lx_absent.bin", 0,
                                          &buf, 0x7fffffff, &fsz,
                                          READING_FIRMWARE);
    t("read/enoent", n == -ENOENT, "expected -ENOENT");
}

int kld_test_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    lx_log("[fwtest] imported drivers/base/firmware_loader/main.c core\n");

    if (lx_os_write_file_atomic(FW_PATH, g_payload, g_len) != 0) {
        lx_log("[fwtest] setup: cannot create ");
        lx_log(FW_PATH);
        lx_log(" (run as root)\n");
        lx_log("[fwtest] 0/1 FAIL\n");
        return 1;
    }

    test_request();
    test_missing();
    test_dotdot();
    test_nowait();
    test_read_file();

    lx_os_remove_file(FW_PATH);

    lx_log("[fwtest] ");
    lx_log_u((unsigned long)g_pass);
    lx_log("/");
    lx_log_u((unsigned long)g_total);
    lx_log(g_pass == g_total ? " PASS\n" : " FAIL\n");
    return g_pass == g_total ? 0 : 1;
}

// end of file.
