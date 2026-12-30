// bridge_test: host checks of src/drivers/usb_bridge.cpp against stub xhci.
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <thread>
#include <chrono>
#include "stub_all.h"
#include "usb_bridge.h"

static int fails;
static void check(const char *what, int ok)
{
    printf("bridge_test %-32s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) fails++;
}
static void wait_flag(bool &f)
{
    for (int i = 0; i < 2000 && !f; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

static int mk_req(UsbBridgeReq &r, uint8_t kind)
{
    memset(&r, 0, sizeof(r));
    r.kind = kind;
    return 0;
}

static void test_badcfg(void)
{
    USB::fake_reset();
    static const uint8_t bad[] = {
        9, 2, 0, 0, 2, 1, 0, 0xe0, 50,
        9, 4, 0, 0, 3, 0xe0, 1, 1, 0,
        7, 5, 0x81, 3, 16, 0, 1,
        7, 5, 0x82, 2, 64, 0, 0,
        7, 5, 0x02, 2, 64, 0, 0,
        9, 4, 1, 0, 5, 0xff, 0, 0, 0,
        7, 5, 0x00, 3, 16, 0, 1,
        7, 5, 0x80, 3, 0, 0, 1,
        7, 5, 0x82, 2, 0, 64, 0,
        7, 5, 0x84, 3, 16, 0, 1,
        3, 5, 0x85, 0,
    };
    memcpy(USB::g_fake_cfg, bad, sizeof(bad));
    USB::g_fake_cfg_len = (int)sizeof(bad);
    USB::g_fake_cfg[2] = (uint8_t)sizeof(bad);
    USB::g_fake_cfg[3] = 0;
    USB::g_fake_cfg[3] = (uint8_t)(sizeof(bad) >> 8);
    UsbBridgeInfo info = {};
    UsbBridge::Open(0x1000, (uint64_t)&info, USB_BRIDGE_BT);
    UsbBridgeReq r; mk_req(r, UB_CONFIG);
    r.setup[0] = 0; r.setup[1] = 9; r.setup[2] = 1; r.tag = 0x1234;
    UsbBridge::Submit(0x1000, (uint64_t)&r);
    UsbBridge::Service();
    uint8_t out[sizeof(UsbBridgeDone) + 8];
    int64_t rc = UsbBridge::Reap(0x1000, (uint64_t)out, sizeof(out));
    bool ep0 = false;
    for (int i = 0; i < USB::g_fake_ep_ndci; i++)
        if (USB::g_fake_ep_dcis[i] == 0 || USB::g_fake_ep_dcis[i] == 1) ep0 = true;
    check("badcfg no dci0/1 configured", !ep0);
    check("badcfg skips bad endpoint descriptors",
          USB::g_fake_ep_ndci == 4 && rc == 1 && USB::g_fake_last_cfg == 1);
    UsbBridge::Release(0x1000);
    UsbBridge::Service();
}

static void test_generation(void)
{
    USB::fake_reset();
    UsbBridgeInfo info = {};
    (void)UsbBridge::Open(0x2000, (uint64_t)&info, USB_BRIDGE_BT);
    UsbBridgeReq r; mk_req(r, UB_CLEAR_HALT);
    r.ep = 0x81; r.tag = 0xaaaa;
    (void)UsbBridge::Submit(0x2000, (uint64_t)&r);
    UsbBridge::Service();
    UsbBridge::Release(0x2000);
    UsbBridge::Service();
    (void)UsbBridge::Open(0x3000, (uint64_t)&info, USB_BRIDGE_BT);
    uint8_t out[sizeof(UsbBridgeDone) + 8];
    int64_t rc = UsbBridge::Reap(0x3000, (uint64_t)out, sizeof(out));
    check("old generation never reaped", rc == 0);
    UsbBridge::Release(0x3000);
    UsbBridge::Service();
}

static void test_filling(void)
{
    USB::fake_reset();
    UsbBridgeInfo info = {};
    UsbBridge::Open(0x4000, (uint64_t)&info, USB_BRIDGE_BT);
    uint8_t data[4] = {1,2,3,4};
    UsbBridgeReq r; mk_req(r, UB_BULK_OUT);
    r.ep = 0x02; r.len = 4; r.data_va = (uint64_t)data; r.tag = 1;
    UAccess::g_block_copy_from = true;
    UAccess::g_block_src = (uint64_t)data;
    UAccess::g_copy_in_blocked = false;
    int blocked_rc = 0;
    std::thread th([&]{ blocked_rc = (int)UsbBridge::Submit(0x4000, (uint64_t)&r); });
    wait_flag(UAccess::g_copy_in_blocked);
    UsbBridge::Release(0x4000);
    UsbBridge::Service();
    UsbBridge::Open(0x5000, (uint64_t)&info, USB_BRIDGE_BT);
    int ok = 0;
    UsbBridgeReq r2;
    for (int i = 0; i < USB_BRIDGE_SLOTS; i++) {
        mk_req(r2, UB_INTR_IN); r2.ep = 0x81; r2.tag = (uint64_t)(100 + i);
        if (UsbBridge::Submit(0x5000, (uint64_t)&r2) == 0) ok++;
    }
    check("stuck S_FILLING slot comes back", ok == USB_BRIDGE_SLOTS);
    {
        std::lock_guard<std::mutex> g(UAccess::g_mu);
        UAccess::g_block_copy_from = false;
    }
    UAccess::g_cv.notify_all();
    th.join();
    check("stale Submit refused after release", blocked_rc < 0);
    UsbBridge::Release(0x5000);
    UsbBridge::Service();
}

static void test_reap_claim(void)
{
    USB::fake_reset();
    UsbBridgeInfo info = {};
    UsbBridge::Open(0x6000, (uint64_t)&info, USB_BRIDGE_BT);
    UsbBridgeReq r; mk_req(r, UB_CLEAR_HALT);
    r.ep = 0x81; r.tag = 0xbbbb;
    UsbBridge::Submit(0x6000, (uint64_t)&r);
    UsbBridge::Service();
    uint8_t o1[sizeof(UsbBridgeDone) + 8], o2[sizeof(UsbBridgeDone) + 8];
    UAccess::g_block_copy_to = true;
    UAccess::g_allow_copy_out_block = false;
    UAccess::g_copy_out_blocked = false;
    std::thread t1([&]{ UsbBridge::Reap(0x6000, (uint64_t)o1, sizeof(o1)); });
    wait_flag(UAccess::g_copy_out_blocked);
    UAccess::g_allow_copy_out_block = true;
    int64_t rc2 = UsbBridge::Reap(0x6000, (uint64_t)o2, sizeof(o2));
    check("second Reap cannot take S_REAPING slot", rc2 == 0);
    {
        std::lock_guard<std::mutex> g(UAccess::g_mu);
        UAccess::g_block_copy_to = false;
    }
    UAccess::g_cv.notify_all();
    t1.join();
    UAccess::g_allow_copy_out_block = false;
    UsbBridge::Release(0x6000);
    UsbBridge::Service();
}

static void test_control_stall(void)
{
    USB::fake_reset();
    UsbBridgeInfo info = {};
    UsbBridge::Open(0x7000, (uint64_t)&info, USB_BRIDGE_BT);
    USB::g_fake_ctl_hang = true;
    uint64_t t0 = Timer::GetRealMs64();
    UsbBridgeReq r; mk_req(r, UB_CONTROL);
    r.setup[0] = 0x80; r.setup[1] = 0; r.tag = 0xcccc;
    UsbBridge::Submit(0x7000, (uint64_t)&r);
    UsbBridge::Service();
    uint64_t dt = Timer::GetRealMs64() - t0;
    uint8_t out[sizeof(UsbBridgeDone) + 8];
    int64_t rc = UsbBridge::Reap(0x7000, (uint64_t)out, sizeof(out));
    check("hung control stalls under 50ms", dt < 50);
    check("hung control stays pending for retry", rc == 0);
    UsbBridge::Release(0x7000);
    UsbBridge::Service();
}

static void test_control_recover(void)
{
    USB::fake_reset();
    UsbBridgeInfo info = {};
    UsbBridge::Open(0x7100, (uint64_t)&info, USB_BRIDGE_BT);
    uint8_t data[8];
    for (int round = 0; round < 3; round++) {
        memset(data, 0, sizeof(data));
        UsbBridgeReq r; mk_req(r, UB_CONTROL);
        r.setup[0] = 0x80; r.setup[1] = 6; r.setup[2] = 0; r.setup[3] = 1;
        r.setup[6] = (uint8_t)sizeof(data);
        r.len = sizeof(data); r.data_va = (uint64_t)data; r.tag = (uint64_t)(0x100 + round);
        UsbBridge::Submit(0x7100, (uint64_t)&r);
        UsbBridge::Service();
        uint8_t slot = USB::GidRuntime(0)->slot;
        xHCI_TRB ev = {};
        ev.parameter = round < 2 ? 0x2200 : 0x3300;   // data stage stall, then status stage stall
        ev.status = (round < 2 ? 6u : 6u) << 24;
        bool got = UsbBridge::OnTransferEvent(0, slot, 1, ev);
        if (round < 2) UsbBridge::Service();
        UsbBridgeDone d;
        uint8_t out[sizeof(UsbBridgeDone) + 8];
        int64_t rc = UsbBridge::Reap(0x7100, (uint64_t)out, sizeof(out));
        memcpy(&d, out, sizeof(d));
        if (round < 2)
            check(round == 0 ? "data-stage stall matches and resets" :
                               "status-stage stall matches and resets",
                  got && rc == 1 && d.status == -32 &&
                  USB::g_fake_ctl_reset == round + 1 && USB::g_fake_ctl_stop == 0);
        else {
            // replace the stall with a success completion on the status trb
            ev.status = 1u << 24;
            UsbBridgeReq ok; mk_req(ok, UB_CONTROL);
            ok.setup[0] = 0x80; ok.setup[1] = 6; ok.setup[2] = 0; ok.setup[3] = 1;
            ok.setup[6] = (uint8_t)sizeof(data);
            ok.len = sizeof(data); ok.data_va = (uint64_t)data;
            UsbBridge::Submit(0x7100, (uint64_t)&ok);
            UsbBridge::Service();
            ev.parameter = 0x3300; ev.status = 1u << 24;
            got = UsbBridge::OnTransferEvent(0, slot, 1, ev);
            rc = UsbBridge::Reap(0x7100, (uint64_t)out, sizeof(out));
            memcpy(&d, out, sizeof(d));
            check("status success reaped", got && rc == 1 && d.status == 0);
        }
    }
    UsbBridge::Release(0x7100);
    UsbBridge::Service();
}

static void test_control_retry(void)
{
    USB::fake_reset();
    UsbBridgeInfo info = {};
    UsbBridge::Open(0x7200, (uint64_t)&info, USB_BRIDGE_BT);
    UsbBridgeReq r; mk_req(r, UB_CONTROL);
    r.setup[0] = 0x80; r.setup[1] = 6; r.setup[2] = 0; r.setup[3] = 1; r.len = 0;
    UsbBridge::Submit(0x7200, (uint64_t)&r);
    UsbBridge::Service();
    int rc = 0;
    for (int i = 0; i < 3; i++) {
        USB::g_fake_ms += 200;
        UsbBridge::Service();
        uint8_t out[sizeof(UsbBridgeDone) + 8];
        rc = (int)UsbBridge::Reap(0x7200, (uint64_t)out, sizeof(out));
        if (i < 2) {
            check(i == 0 ? "control timeout retried once" : "control timeout retried twice", rc == 0);
            USB::g_fake_ms += 100;   // past retry_at
            UsbBridge::Service();
        }
    }
    UsbBridgeDone d;
    uint8_t out[sizeof(UsbBridgeDone) + 8];
    // the third timeout completed the slot; Reap above already took it
    check("control fails after 3 tries", rc == 1 && USB::g_fake_ctl_stop == 3);
    UsbBridge::Release(0x7200);
    UsbBridge::Service();
    (void)d;
}

static void test_open_release_leak(void)
{
    USB::fake_reset();
    UsbBridgeInfo info = {};
    for (int i = 0; i < 100; i++) {
        uint64_t as = 0x8000;
        UsbBridge::Open(as, (uint64_t)&info, USB_BRIDGE_BT);
        UsbBridgeReq r; mk_req(r, UB_CONTROL);
        r.setup[0] = 0x80; r.setup[1] = 6; r.len = 0;
        UsbBridge::Submit(as, (uint64_t)&r);
        UsbBridge::Service();
        UsbBridge::Release(as);
    UsbBridge::Service();
    }
    UsbBridge::Open(0x8000, (uint64_t)&info, USB_BRIDGE_BT);
    int ok = 0;
    for (int i = 0; i < USB_BRIDGE_SLOTS; i++) {
        UsbBridgeReq r; mk_req(r, UB_BULK_OUT);
        r.ep = 0x02; r.len = 0; r.tag = (uint64_t)i;
        if (UsbBridge::Submit(0x8000, (uint64_t)&r) == 0) ok++;
    }
    check("100 open/release no slot leak", ok == USB_BRIDGE_SLOTS);
    UsbBridge::Release(0x8000);
    UsbBridge::Service();
}

static void test_release_teardown(void)
{
    USB::fake_reset();
    static const uint8_t cfg[] = {
        9, 2, 25, 0, 1, 1, 0, 0x80, 50,
        9, 4, 0, 0, 1, 3, 0, 0, 0,
        7, 5, 0x81, 3, 16, 0, 1,
    };
    memcpy(USB::g_fake_cfg, cfg, sizeof(cfg));
    USB::g_fake_cfg_len = (int)sizeof(cfg);
    USB::g_fake_cfg[2] = (uint8_t)sizeof(cfg);
    USB::g_fake_cfg[3] = 0;
    UsbBridgeInfo info = {};
    check("release open", UsbBridge::Open(0x9000, (uint64_t)&info, USB_BRIDGE_BT) == 0);
    UsbBridgeReq r; mk_req(r, UB_CONFIG);
    r.setup[0] = 0; r.setup[1] = 9; r.setup[2] = 1;
    UsbBridge::Submit(0x9000, (uint64_t)&r);
    UsbBridge::Service();
    uint8_t out[sizeof(UsbBridgeDone) + 16];
    UsbBridge::Reap(0x9000, (uint64_t)out, sizeof(out));
    mk_req(r, UB_INTR_IN); r.ep = 0x81; r.len = 8; r.tag = 0x55;
    UsbBridge::Submit(0x9000, (uint64_t)&r);
    UsbBridge::Service();
    USB::g_fake_cmd_n = 0;
    int free_before = USB::g_fake_pmm_frees;
    UsbBridge::Release(0x9000);
    bool refused_before = UsbBridge::Open(0x9001, (uint64_t)&info, USB_BRIDGE_BT) == -11;
    check("Open refuses until teardown finishes", refused_before);
    UsbBridge::Service();
    bool saw_stop = false, saw_set = false, saw_drop = false;
    int last_stop = -1, last_set = -1, last_drop = -1;
    for (int i = 0; i < USB::g_fake_cmd_n; i++) {
        int t = USB::g_fake_cmd_types[i];
        if (t == 15) { saw_stop = true; last_stop = i; }
        if (t == 16) { saw_set = true; last_set = i; }
        if (t == 12) { saw_drop = true; last_drop = i; }
    }
    check("teardown stops endpoint", saw_stop);
    check("teardown sets dequeue after stop", saw_set && last_stop < last_set);
    check("teardown drops endpoints", saw_drop && last_set < last_drop);
    check("teardown frees only after commands", USB::g_fake_pmm_frees > free_before && saw_drop);
    check("Open succeeds after teardown", UsbBridge::Open(0x9001, (uint64_t)&info, USB_BRIDGE_BT) == 0);
    UsbBridge::Release(0x9001);
    UsbBridge::Service();
    // 20 kill/restart cycles must not leak slots or buffers
    int ok = 1;
    for (int round = 0; round < 20; round++) {
        uint64_t as = 0x9100 + (uint64_t)round * 2;
        if (UsbBridge::Open(as, (uint64_t)&info, USB_BRIDGE_BT) != 0) { ok = 0; break; }
        mk_req(r, UB_INTR_IN); r.ep = 0x81; r.len = 8;
        UsbBridge::Submit(as, (uint64_t)&r);
        UsbBridge::Service();
        UsbBridge::Release(as);
        UsbBridge::Service();
    }
    check("20 kill/restart cycles", ok);
}


static void setup_one_intr(const char *tag, uint64_t as)
{
    static const uint8_t cfg[] = {
        9, 2, 25, 0, 1, 1, 0, 0x80, 50,
        9, 4, 0, 0, 1, 3, 0, 0, 0,
        7, 5, 0x81, 3, 16, 0, 1,
    };
    memcpy(USB::g_fake_cfg, cfg, sizeof(cfg));
    USB::g_fake_cfg_len = (int)sizeof(cfg);
    USB::g_fake_cfg[2] = (uint8_t)sizeof(cfg);
    USB::g_fake_cfg[3] = 0;
    UsbBridgeInfo info = {};
    check(tag, UsbBridge::Open(as, (uint64_t)&info, USB_BRIDGE_BT) == 0);
    UsbBridgeReq r; mk_req(r, UB_CONFIG);
    r.setup[0] = 0; r.setup[1] = 9; r.setup[2] = 1;
    UsbBridge::Submit(as, (uint64_t)&r);
    UsbBridge::Service();
    uint8_t out[sizeof(UsbBridgeDone) + 16];
    UsbBridge::Reap(as, (uint64_t)out, sizeof(out));
    mk_req(r, UB_INTR_IN); r.ep = 0x81; r.len = 8; r.tag = 0x77;
    UsbBridge::Submit(as, (uint64_t)&r);
    UsbBridge::Service();
}
static int count_cmd(int type)
{
    int n = 0;
    for (int i = 0; i < USB::g_fake_cmd_n; i++) if (USB::g_fake_cmd_types[i] == type) n++;
    return n;
}
static void test_release_timeout(void)
{
    USB::fake_reset();
    setup_one_intr("timeout setup", 0xA000);
    USB::g_fake_cmd_n = 0; USB::g_fake_max_timeout = 0;
    USB::g_fake_hang_type = 15;
    int free_before = USB::g_fake_pmm_frees;
    UsbBridge::Release(0xA000);
    for (int i = 0; i < 80; i++) {
        UsbBridge::Service();
        USB::g_fake_ms += 50;
    }
    check("hang stop: three Stop Endpoint tries", count_cmd(15) == 3);
    check("hang stop: reset device after tries", count_cmd(17) == 1);
    check("hang stop: teardown command timeout <= 100 ms", USB::g_fake_max_timeout <= 100);
    check("hang stop: reset success frees buffers", USB::g_fake_pmm_frees > free_before);
    UsbBridgeInfo info = {};
    check("hang stop: State freed, Open works", UsbBridge::Open(0xA001, (uint64_t)&info, USB_BRIDGE_BT) == 0);
    UsbBridge::Release(0xA001);
    UsbBridge::Service();
}
static void test_release_cc11(void)
{
    USB::fake_reset();
    setup_one_intr("cc11 setup", 0xB000);
    USB::g_fake_cmd_n = 0; USB::g_fake_max_timeout = 0;
    USB::g_fake_cc_mask = (1u << 15) | (1u << 17);
    USB::g_fake_cc_code = 11;
    USB::g_fake_pmm_frees = 0;
    UsbBridge::Release(0xB000);
    for (int i = 0; i < 80; i++) {
        UsbBridge::Service();
        USB::g_fake_ms += 50;
    }
    check("cc11 stop: three Stop Endpoint tries", count_cmd(15) == 3);
    check("cc11 stop: reset device after tries", count_cmd(17) == 1);
    check("cc11 stop: teardown command timeout <= 100 ms", USB::g_fake_max_timeout <= 100);
    check("cc11 reset failed: buffers leaked, not freed", USB::g_fake_pmm_frees == 0);
    UsbBridgeInfo info = {};
    check("cc11 reset failed: State freed, Open works", UsbBridge::Open(0xB001, (uint64_t)&info, USB_BRIDGE_BT) == 0);
    UsbBridge::Release(0xB001);
    UsbBridge::Service();
}

int main(int argc, char **argv)
{
    const char *t = argc > 1 ? argv[1] : "all";
    if (!strcmp(t, "all") || !strcmp(t, "badcfg")) test_badcfg();
    if (!strcmp(t, "all") || !strcmp(t, "generation")) test_generation();
    if (!strcmp(t, "all") || !strcmp(t, "filling")) test_filling();
    if (!strcmp(t, "all") || !strcmp(t, "reap_claim")) test_reap_claim();
    if (!strcmp(t, "all") || !strcmp(t, "control_stall")) test_control_stall();
    if (!strcmp(t, "all") || !strcmp(t, "control_recover")) test_control_recover();
    if (!strcmp(t, "all") || !strcmp(t, "control_retry")) test_control_retry();
    if (!strcmp(t, "all") || !strcmp(t, "open_release_leak")) test_open_release_leak();
    if (!strcmp(t, "all") || !strcmp(t, "release_teardown")) test_release_teardown();
    if (!strcmp(t, "all") || !strcmp(t, "release_timeout")) test_release_timeout();
    if (!strcmp(t, "all") || !strcmp(t, "release_cc11")) test_release_cc11();
    printf("bridge_test %s %s\n", t, fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
