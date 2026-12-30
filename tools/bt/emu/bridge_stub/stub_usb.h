#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>

struct xHCI_TRB { uint64_t parameter; uint32_t status; uint32_t control; };
#define TRB_CYCLE 1u
#define TRB_ENT 2u
#define TRB_ISP 4u
#define TRB_IOC 16u
#define TRB_IDT 64u
#define TRB_TYPE(n) ((uint32_t)(n) << 10)
#define TRB_LINK 6
#define TRB_NORMAL 1
#define TRB_ISOCH 5
#define TRB_ISO_SIA (1u << 31)
#define TRB_CONFIG_EP 12
#define TRB_RESET_EP 14
#define TRB_STOP_EP 15
#define TRB_SET_TR_DEQ 16
#define TRB_RESET_DEV 17
#define TRB_TRANSFER_EVT 32
#define TRB_PORT_STATUS 34
#define TRB_CC_SUCCESS 1
#define TRB_CC_SHORT_PKT 13
#define USB_MAX_DEVICES 32

struct USBDeviceInfo { uint16_t vendor_id, product_id; uint8_t dev_class, dev_subclass, connected; };
struct USBDeviceRuntime { uint8_t speed; uint8_t slot; uint32_t* input_ctx; bool has_video; uint8_t* device_ctx; };
struct XhciState { USBDeviceRuntime x_runtime[USB_MAX_DEVICES]; uint32_t x_ctx_stride; uint32_t in_ctx[USB_MAX_DEVICES][64]; uint32_t ep_ctx[USB_MAX_DEVICES][32][8]; };
#define USB_SPEED_FULL 1
#define USB_SPEED_HIGH 3
#define USB_SPEED_SUPER 5

namespace USB {
extern XhciState g_fake_xs[4];
extern XhciState* S;
extern int g_fake_gid;
extern bool g_fake_ctl_hang;
extern uint64_t g_fake_ms;
extern uint32_t g_fake_ep_writes;
extern int g_fake_ep_dcis[64];
extern int g_fake_ep_ndci;
extern uint32_t g_fake_last_cfg;
extern int g_fake_cfg_fail;
extern uint8_t g_fake_cfg[512];
extern int g_fake_cfg_len;
void fake_reset();
int ControllerCount();
bool GidValid(int gid);
const USBDeviceInfo* GidInfo(int gid);
const USBDeviceRuntime* GidRuntime(int gid);
int GidCtl(int gid);
int GidIdx(int gid);
bool GidControl(int gid, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx, uint16_t len, void* data);
bool GidControlEx(int gid, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx, uint16_t len, void* data, uint32_t timeout_ms, bool* timed_out);
bool GidGetConfig(int gid, int index, uint8_t* buf, int cap, int* out_len);
bool GidGetConfigEx(int gid, int index, uint8_t* buf, int cap, int* out_len, uint32_t timeout_ms, bool* timed_out);
bool GidSetConfig(int gid, uint8_t config);
bool GidSetConfigEx(int gid, uint8_t config, uint32_t timeout_ms, bool* timed_out);
void UseController(int ctl);
uint32_t* InputControlCtx(int idx);
uint32_t* SlotCtx(int idx);
uint32_t* EndpointCtx(int idx, int dci);
bool SubmitCommand(xHCI_TRB* cmd, xHCI_TRB* res);
bool SubmitCommandTimeout(xHCI_TRB* cmd, xHCI_TRB* res, uint32_t timeout_ms);
bool ControlEnqueue(int idx, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx2, uint16_t len, void* data, uint64_t* trbs, int* ntrbs);
void RecoverControl(int gid);
void StopControl(int gid);
extern int g_fake_ctl_reset;
extern int g_fake_ctl_stop;
extern int g_fake_cmd_types[256];
extern int g_fake_cmd_n;
extern int g_fake_pmm_frees;
extern int g_fake_hang_type;
extern uint32_t g_fake_cc_mask;
extern int g_fake_cc_code;
extern uint32_t g_fake_max_timeout;
void WriteDoorbell(uint32_t slot, uint32_t val);
bool RecoverEp(int idx, uint8_t dci, xHCI_TRB* ring, int ring_idx, bool cycle);
}
