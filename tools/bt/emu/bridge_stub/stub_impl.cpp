#include "stub_all.h"
#include <cstdint>
#include <thread>
#include <chrono>

namespace USB {
XhciState g_fake_xs[4];
XhciState* S = &g_fake_xs[0];
int g_fake_gid = 0;
bool g_fake_ctl_hang = false;
uint64_t g_fake_ms = 1000;
uint32_t g_fake_ep_writes = 0;
int g_fake_ep_dcis[64];
int g_fake_ep_ndci = 0;
uint32_t g_fake_last_cfg = 0;
int g_fake_cfg_fail = 0;
uint8_t g_fake_cfg[512];
int g_fake_cfg_len = 0;
int g_fake_ctl_reset = 0;
int g_fake_ctl_stop = 0;
int g_fake_cmd_types[256];
int g_fake_cmd_n = 0;
int g_fake_pmm_frees = 0;
int g_fake_hang_type = 0;
uint32_t g_fake_cc_mask = 0;
int g_fake_cc_code = 0;
uint32_t g_fake_max_timeout = 0;

void fake_reset() {
    for (int i = 0; i < 4; i++) {
        memset(&g_fake_xs[i], 0, sizeof(g_fake_xs[i]));
        g_fake_xs[i].x_ctx_stride = 4;
        for (int j = 0; j < USB_MAX_DEVICES; j++) {
            g_fake_xs[i].x_runtime[j].slot = (uint8_t)(j + 1);
            g_fake_xs[i].x_runtime[j].speed = USB_SPEED_HIGH;
            g_fake_xs[i].x_runtime[j].input_ctx = g_fake_xs[i].in_ctx[j];
        }
    }
    S = &g_fake_xs[0];
    g_fake_gid = 0;
    g_fake_ctl_hang = false;
    g_fake_ms = 1000;
    g_fake_ep_writes = 0;
    g_fake_ep_ndci = 0;
    g_fake_last_cfg = 0;
    g_fake_cfg_fail = 0;
    g_fake_cfg_len = 0;
    g_fake_ctl_reset = 0;
    g_fake_ctl_stop = 0;
    g_fake_cmd_n = 0;
    g_fake_pmm_frees = 0;
    g_fake_hang_type = 0;
    g_fake_cc_mask = 0;
    g_fake_cc_code = 0;
    g_fake_max_timeout = 0;
}
int ControllerCount() { return 1; }
bool GidValid(int gid) { return gid >= 0 && gid < USB_MAX_DEVICES; }
static USBDeviceInfo g_info = { 0x8087, 0x0036, 0xe0, 1, 1 };
static USBDeviceRuntime g_rt = { USB_SPEED_HIGH, 3, nullptr, false };
const USBDeviceInfo* GidInfo(int gid) { (void)gid; return &g_info; }
const USBDeviceRuntime* GidRuntime(int gid) {
    static USBDeviceRuntime r;
    int idx = GidIdx(gid);
    r = g_fake_xs[GidCtl(gid)].x_runtime[idx];
    return &r;
}
int GidCtl(int gid) { (void)gid; return 0; }
int GidIdx(int gid) { (void)gid; return 3; }
bool GidControl(int gid, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx, uint16_t len, void* data) {
    (void)gid; (void)rt; (void)req; (void)val; (void)idx; (void)len; (void)data;
    if (g_fake_ctl_hang) { g_fake_ms += 5000; return false; }
    g_fake_ms += 1;
    return true;
}
bool GidControlEx(int gid, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx, uint16_t len, void* data, uint32_t timeout_ms, bool* timed_out) {
    if (timed_out) *timed_out = false;
    if (g_fake_ctl_hang) {
        g_fake_ms += timeout_ms > 50 ? 50 : timeout_ms;
        if (timed_out) *timed_out = true;
        return false;
    }
    (void)gid; (void)rt; (void)req; (void)val; (void)idx; (void)len; (void)data;
    g_fake_ms += 1;
    return true;
}
bool GidGetConfig(int gid, int index, uint8_t* buf, int cap, int* out_len) {
    bool to = false;
    return GidGetConfigEx(gid, index, buf, cap, out_len, 5000, &to);
}
bool GidGetConfigEx(int gid, int index, uint8_t* buf, int cap, int* out_len, uint32_t timeout_ms, bool* timed_out) {
    (void)gid; (void)index; (void)timeout_ms;
    if (timed_out) *timed_out = false;
    if (g_fake_cfg_fail || g_fake_cfg_len <= 0 || cap < 9) return false;
    int n = g_fake_cfg_len < cap ? g_fake_cfg_len : cap;
    memcpy(buf, g_fake_cfg, (size_t)n);
    if (out_len) *out_len = n;
    g_fake_ms += 1;
    return true;
}
bool GidSetConfig(int gid, uint8_t config) {
    bool to = false;
    return GidSetConfigEx(gid, config, 5000, &to);
}
bool GidSetConfigEx(int gid, uint8_t config, uint32_t timeout_ms, bool* timed_out) {
    (void)gid; (void)timeout_ms;
    if (timed_out) *timed_out = false;
    g_fake_last_cfg = config;
    g_fake_ms += 1;
    return true;
}
bool ControlEnqueue(int idx, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx2, uint16_t len, void* data, uint64_t* trbs, int* ntrbs) {
    (void)idx; (void)rt; (void)req; (void)val; (void)idx2; (void)data;
    if (trbs && ntrbs) {
        int n = 0;
        trbs[n++] = 0x1100;
        if (len > 0) trbs[n++] = 0x2200;
        trbs[n++] = 0x3300;
        *ntrbs = n;
    }
    g_fake_ms += 1;
    return true;
}
void RecoverControl(int gid) { (void)gid; g_fake_ctl_reset++; }
void StopControl(int gid) { (void)gid; g_fake_ctl_stop++; }
void UseController(int ctl) { S = &g_fake_xs[ctl & 3]; }
uint32_t* InputControlCtx(int idx) { return &S->in_ctx[idx][0]; }
uint32_t* SlotCtx(int idx) { return &S->in_ctx[idx][0]; }
uint32_t* EndpointCtx(int idx, int dci) {
    g_fake_ep_writes++;
    if (g_fake_ep_ndci < 64) g_fake_ep_dcis[g_fake_ep_ndci++] = dci;
    return &S->ep_ctx[idx][dci][0];
}
bool SubmitCommandTimeout(xHCI_TRB* cmd, xHCI_TRB* res, uint32_t timeout_ms) {
    int type = cmd ? (int)((cmd->control >> 10) & 0x3F) : 0;
    if (cmd && g_fake_cmd_n < 256) g_fake_cmd_types[g_fake_cmd_n++] = type;
    if (timeout_ms > g_fake_max_timeout) g_fake_max_timeout = timeout_ms;
    if (g_fake_hang_type == type) { g_fake_ms += timeout_ms; return false; }
    if (res) {
        memset(res, 0, sizeof(*res));
        int cc = (g_fake_cc_mask & (1u << type)) ? g_fake_cc_code : TRB_CC_SUCCESS;
        res->status = (uint32_t)cc << 24;
    }
    return true;
}
bool SubmitCommand(xHCI_TRB* cmd, xHCI_TRB* res) {
    return SubmitCommandTimeout(cmd, res, 5000);
}
void WriteDoorbell(uint32_t slot, uint32_t val) { (void)slot; (void)val; }
bool RecoverEp(int idx, uint8_t dci, xHCI_TRB* ring, int ring_idx, bool cycle) {
    (void)idx; (void)dci; (void)ring; (void)ring_idx; (void)cycle; return true;
}
}

uint64_t KernelPhysOf(const void* p) { return (uint64_t)((uintptr_t)p & ~0xFFFull); }
namespace PMM { void* AllocBytes(uint32_t n) { return calloc(1, n); } void FreeBytes(void* p, uint32_t) { USB::g_fake_pmm_frees++; free(p); } }
namespace SerialLogger { void Log(const char*) {} void LogDec(int) {} }
namespace Timer { uint64_t GetRealMs64() { return USB::g_fake_ms; } }

namespace UAccess {
std::mutex g_mu;
std::condition_variable g_cv;
bool g_block_copy_from = false;
bool g_block_copy_to = false;
bool g_copy_in_blocked = false;
bool g_copy_out_blocked = false;
bool g_allow_copy_out_block = false;
uint64_t g_block_src = 0;

bool CopyFromUser(void* dst, uint64_t src, uint64_t n) {
    if (g_block_copy_from && (g_block_src == 0 || src == g_block_src)) {
        std::unique_lock<std::mutex> l(g_mu);
        g_copy_in_blocked = true;
        g_cv.notify_all();
        g_cv.wait(l, []{ return !g_block_copy_from; });
    }
    memcpy(dst, (const void*)(uintptr_t)src, (size_t)n);
    return false;
}
bool CopyToUser(uint64_t dst, const void* src, uint64_t n) {
    if (g_block_copy_to && !g_allow_copy_out_block) {
        std::unique_lock<std::mutex> l(g_mu);
        g_copy_out_blocked = true;
        g_cv.notify_all();
        g_cv.wait(l, []{ return !g_block_copy_to; });
    }
    memcpy((void*)(uintptr_t)dst, src, (size_t)n);
    return false;
}
}
