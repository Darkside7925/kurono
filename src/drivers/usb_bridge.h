#pragma once
// usb bridge: hands one usb device that the native xhci driver owns to a kld
// container, which drives it with its own usbcore. a container gets one
// device: btusb gets the bluetooth controller (class e0/01), uvc gets the usb
// video camera (class 0e). the controller, the keyboard and the mouse stay
// native.
#include "../kernel/types.h"

#define USB_BRIDGE_DEVS       4
#define USB_BRIDGE_SLOTS      48
#define USB_BRIDGE_DATA       (128 * 1024)   // one urb's buffer, never crosses 64k
#define USB_BRIDGE_EPS        8
#define USB_BRIDGE_PKTS       32

// request kinds, shared with kld/lx_emul/kimpl/lx_usbbridge.c
enum {
    UB_CONTROL = 0, UB_INTR_IN = 1, UB_BULK_IN = 2, UB_BULK_OUT = 3,
    UB_CONFIG = 4, UB_CLEAR_HALT = 5, UB_ISOCH_IN = 6, UB_ISOCH_OUT = 7,
    UB_SET_ALT = 8
};

// which device a container asked for
enum { USB_BRIDGE_BT = 0, USB_BRIDGE_UVC = 1 };

struct UsbBridgePkt {
    uint32_t offset;
    uint32_t length;
};

struct UsbBridgePktDone {
    uint32_t actual;
    int32_t  status;      // 0, or a negative linux errno
};

struct UsbBridgeReq {
    uint64_t tag;
    uint8_t  kind;
    uint8_t  ep;
    uint16_t pad;
    uint32_t len;
    uint64_t data_va;
    uint8_t  setup[8];
    uint32_t npkt;
    uint32_t pad2;
    struct UsbBridgePkt pkt[USB_BRIDGE_PKTS];
};

struct UsbBridgeDone {
    uint64_t tag;
    int32_t  status;      // 0, or a negative linux errno
    uint32_t actual;
    uint32_t npkt;
    uint32_t pad;
    struct UsbBridgePktDone pkt[USB_BRIDGE_PKTS];
    // in data follows: actual bytes, or packed packet bytes for isoc
};

struct UsbBridgeInfo {
    uint32_t speed;       // USB_SPEED_*
    uint16_t vendor, product;
};

struct xHCI_TRB;

class UsbBridge {
public:
    // kurono.bt.usb=vvvv:pppp / kurono.cam.usb=vvvv:pppp pick a device that is
    // not the default class
    static void ParseFlags(const char* cmdline);
    // is there a device of this kind to hand over?
    static bool HaveCandidate(int want = USB_BRIDGE_BT);

    // broker ops, called with the container's address space active
    static int64_t Open(uint64_t as, uint64_t info_va, int want);
    static int64_t Submit(uint64_t as, uint64_t req_va);
    static int64_t Reap(uint64_t as, uint64_t out_va, uint64_t cap);
    static int64_t Cancel(uint64_t as, uint64_t ep);
    static void    Release(uint64_t as);

    // driver side, from USB::PollHID and the event drains
    static void Service();
    static bool OnTransferEvent(int ctl, uint8_t slot, uint8_t dci, const xHCI_TRB& ev);
    static void OnDeviceGone(int ctl, int idx);
    static void SimulateGone(int want);
    static void TestDump(uint64_t as);   // test hook
    static uint32_t ReattachCount();        // replugs that reused a gone slot

    // test hooks for the container-kill and unplug checks
    struct TestResult {
        uint32_t endpoints_stopped;
        uint32_t slots_returned;
        uint32_t bytes_changed;
        uint32_t slots_in_use;
        uint32_t records;
        bool     valid;
    };
    static bool TestArm(uint64_t as, uint8_t pattern);
    static bool TestCaptureReady();
    static void TestCheck(TestResult* out);
    static void TestReleaseHeld();
    static uint32_t TestSlotsInUse(uint64_t as);
    static uint32_t TestInFlightIn(uint64_t as);
    static bool SelfTest();   // run_set_alt endpoint plan test (kurono.usbtest=1)

private:
    static bool FindCandidate(int want, int* gid, int skip_dev);
    static void RunControl(int s, int b);
    static void RunConfig(int s, int b);
    static void RunSetAlt(int s, int b);
    static void RunCancel();
    static void Queue(int s, int b);
    static void QueueIso(int s, int b);
    static bool StopEp(int b, int e);
    static bool DropEndpoints(int b, uint32_t bits);
    static void FinishRelease(int b);
};
