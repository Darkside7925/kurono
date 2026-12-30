#pragma once
//  kurono os - usb (xhci) host controller driver
//  supports usb 3.0/2.0/1.1 via xhci (extensible host controller interface)
#include "../kernel/types.h"

#define XHCI_CAP_CAPLENGTH   0x00
#define XHCI_CAP_HCIVERSION  0x02
#define XHCI_CAP_HCSPARAMS1  0x04
#define XHCI_CAP_HCSPARAMS2  0x08
#define XHCI_CAP_HCSPARAMS3  0x0C
#define XHCI_CAP_HCCPARAMS1  0x10
#define XHCI_CAP_DBOFF       0x14
#define XHCI_CAP_RTSOFF      0x18

#define XHCI_OP_USBCMD       0x00
#define XHCI_OP_USBSTS       0x04
#define XHCI_OP_DNCTRL       0x14
#define XHCI_OP_CRCR         0x18
#define XHCI_OP_DCBAAP       0x30
#define XHCI_OP_CONFIG       0x38
#define XHCI_OP_PORTSC(n)    (0x400 + (n) * 0x10)

#define XHCI_CMD_RUN          (1 << 0)
#define XHCI_CMD_HCRESET      (1 << 1)
#define XHCI_CMD_INTE         (1 << 2)

#define XHCI_STS_HCH          (1 << 0)
#define XHCI_STS_HSE           (1 << 2)
#define XHCI_STS_CNR           (1 << 11)

#define XHCI_PORTSC_CCS       (1 << 0)   // current connect status
#define XHCI_PORTSC_PED       (1 << 1)   // port enabled
#define XHCI_PORTSC_PR        (1 << 4)   // port reset
#define XHCI_PORTSC_PLS_MASK  (0xF << 5) // port link state
#define XHCI_PORTSC_PP        (1 << 9)   // port power
#define XHCI_PORTSC_SPEED(x)  (((x) >> 10) & 0xF)

#define USB_SPEED_FULL   1
#define USB_SPEED_LOW    2
#define USB_SPEED_HIGH   3
#define USB_SPEED_SUPER  4

#define TRB_NORMAL        1
#define TRB_SETUP_STAGE   2
#define TRB_DATA_STAGE    3
#define TRB_STATUS_STAGE  4
#define TRB_LINK          6
#define TRB_EVENT_DATA    7
#define TRB_NOOP          8
#define TRB_ENABLE_SLOT   9
#define TRB_DISABLE_SLOT  10
#define TRB_ADDRESS_DEV   11
#define TRB_CONFIG_EP     12
#define TRB_RESET_EP      14
#define TRB_STOP_EP       15
#define TRB_SET_TR_DEQ    16
#define TRB_RESET_DEV     17
#define TRB_TRANSFER_EVT  32
#define TRB_CMD_COMPLETE  33
#define TRB_PORT_STATUS   34

// transfer request block control-field helpers
#define TRB_TYPE(t)        ((uint32_t)(t) << 10)   // bits 15:10 = trb type
#define TRB_CYCLE          (1u << 0)               // cycle bit
#define TRB_ENT            (1u << 1)               // evaluate-next-trb / toggle-cycle on link
#define TRB_ISP            (1u << 2)               // interrupt-on-short-packet
#define TRB_CHAIN          (1u << 4)               // chain bit
#define TRB_IOC            (1u << 5)               // interrupt-on-completion
#define TRB_IDT            (1u << 6)               // immediate data (setup stage)
#define TRB_DIR_IN         (1u << 16)              // data/status stage direction = device->host
#define TRB_TRT_NO_DATA    (0u << 16)              // setup: no data stage
#define TRB_TRT_OUT_DATA   (2u << 16)              // setup: out data stage
#define TRB_TRT_IN_DATA    (3u << 16)              // setup: in data stage

// completion codes reported in event trb status[31:24]
#define TRB_CC_SUCCESS     1
#define TRB_CC_SHORT_PKT   13

// erdp event-handler-busy bit
#define XHCI_ERDP_EHB      (1u << 3)

// standard usb request / descriptor constants
#define USB_REQ_GET_DESCRIPTOR  0x06
#define USB_REQ_SET_CONFIG      0x09
#define USB_REQ_SET_INTERFACE   0x0B
#define USB_REQ_CLEAR_FEATURE   0x01
#define USB_DESC_DEVICE         0x01
#define USB_DESC_CONFIG         0x02
#define USB_DESC_HID            0x21
#define USB_DESC_REPORT         0x22
#define USB_DESC_SS_EP_COMP     0x30   // superspeed endpoint companion
// hid class-specific requests on the interface
#define HID_REQ_SET_PROTOCOL    0x0B
#define HID_PROTO_BOOT          0
#define HID_PROTO_REPORT        1

// kurono hid device categories used by the poll dispatcher
#define USB_HID_NONE       0
#define USB_HID_KEYBOARD   1
#define USB_HID_MOUSE      2
#define USB_HID_HUB        3
#define USB_HID_CONTROLS   4   // volume and play buttons of headphones

// usb hub class (usb 2.0 chapter 11, usb 3.x chapter 10)
#define USB_CLASS_HUB             0x09
#define USB_DESC_HUB              0x29
#define USB_DESC_HUB_SS           0x2A
#define USB_HUB_PROTO_FS          0
#define USB_HUB_PROTO_HS_SINGLE   1
#define USB_HUB_PROTO_HS_MULTI    2
#define USB_HUB_PROTO_SS          3
#define USB_HUB_REQ_SET_DEPTH     0x0C
#define USB_HUB_REQ_CLEAR_TT      0x08
#define USB_HUB_REQ_RESET_TT      0x09
#define USB_HUB_FEAT_C_HUB_LOCAL_POWER 0
#define USB_HUB_FEAT_C_HUB_OVERCURRENT 1
#define USB_HUB_FEAT_PORT_ENABLE         1
#define USB_HUB_FEAT_PORT_RESET          4
#define USB_HUB_FEAT_PORT_LINK_STATE     5
#define USB_HUB_FEAT_PORT_POWER          8
#define USB_HUB_FEAT_C_PORT_CONNECTION   16
#define USB_HUB_FEAT_C_PORT_ENABLE       17
#define USB_HUB_FEAT_C_PORT_SUSPEND      18
#define USB_HUB_FEAT_C_PORT_OVER_CURRENT 19
#define USB_HUB_FEAT_C_PORT_RESET        20
#define USB_HUB_FEAT_C_PORT_LINK_STATE   25
#define USB_HUB_FEAT_C_PORT_CONFIG_ERROR 26
#define USB_HUB_FEAT_BH_PORT_RESET       28
#define USB_HUB_FEAT_C_BH_PORT_RESET     29
#define USB_HUB_PORT_CONNECTION  0x0001
#define USB_HUB_PORT_ENABLE      0x0002
#define USB_HUB_PORT_SUSPEND     0x0004
#define USB_HUB_PORT_OVER_CURRENT 0x0008
#define USB_HUB_PORT_RESET       0x0010
#define USB_HUB_PORT_POWER       0x0100
#define USB_HUB_PORT_LOW_SPEED   0x0200
#define USB_HUB_PORT_HIGH_SPEED  0x0400
#define USB_HUB_PORT_LINK_STATE  0x01E0
#define USB_HUB_SS_PORT_POWER    0x0200
#define USB_HUB_SS_PORT_SPEED    0x1C00
#define USB_HUB_PORT_C_CONNECTION  0x0001
#define USB_HUB_PORT_C_ENABLE      0x0002
#define USB_HUB_PORT_C_SUSPEND     0x0004
#define USB_HUB_PORT_C_OVER_CURRENT 0x0008
#define USB_HUB_PORT_C_RESET       0x0010
#define USB_HUB_PORT_C_LINK_STATE  0x0040
#define USB_HUB_PORT_C_CONFIG_ERROR 0x0080
#define USB_HUB_PORT_C_BH_RESET    0x0020
#define USB_HUB_SS_LS_U0           0x0000
// xhci route strings have one 4 bit nibble per tier, so a tier carries at
// most 15 ports; deeper chains than this cannot be described to the xhc.
#define USB_HUB_MAX_ROUTE_PORTS    15
#define USB_MAX_HUB_DEPTH          6

// one parsed hid report layout (report protocol decoding)
struct UsbHidField {
    bool     valid;
    bool     relative;
    uint16_t off;        // bit offset inside the report data (after the id byte)
    uint8_t  size;       // bits
    int32_t  lmin;
    int32_t  lmax;
};

struct UsbHidLayout {
    bool        used;
    uint8_t     id;          // report id, 0 = reports carry no id byte
    uint8_t     kind;        // collection hint: 1 keyboard, 2 mouse
    UsbHidField x, y, wheel;
    uint16_t    btn_off;
    uint8_t     btn_count;
    uint16_t    mod_off;
    uint8_t     mod_count;
    uint16_t    key_off;
    uint16_t    key_count;
    uint8_t     key_size;
    uint16_t    bmp_off;     // one bit per key from usage bmp_base on (n-key keyboards)
    uint16_t    bmp_count;
    uint8_t     bmp_base;
    bool        has_led;     // an output report with the lock lights under this id
    bool        has_mouse;
    bool        has_kbd;
};

// one button of the consumer page: pressed while the field holds `match`.
struct UsbHidButton {
    uint8_t  id;
    uint8_t  size;
    uint8_t  key;            // the keyboard-page usage it is passed on as
    uint16_t off;
    uint32_t match;
};
#define USB_HID_BUTTONS    16

struct xHCI_TRB;   // defined below; the endpoint struct only stores pointers

// one interrupt-in endpoint on a device. hid devices may expose several
// (gaming mice: mouse + macro keyboard, combo keyboards), and a hub's status
// change endpoint uses the same transport.
struct UsbIntrEp {
    bool        used;
    uint8_t     role;        // USB_HID_KEYBOARD / _MOUSE / _HUB
    uint8_t     iface;       // interface number the endpoint belongs to
    uint8_t     ep_addr;     // endpoint address incl. 0x80 in-direction
    uint8_t     ep_id;       // xhci dci / doorbell target
    uint8_t     interval;    // bInterval from the endpoint descriptor
    bool        boot;        // interface offers the boot protocol

    xHCI_TRB*   ring;
    int         idx;
    bool        cycle;
    uint8_t*    buf;
    int         buf_len;
    bool        armed;
    UsbHidLayout hid[4];     // report ids parsed from this interface
    int         hid_n;
    UsbHidButton btn[USB_HID_BUTTONS];   // role USB_HID_CONTROLS only
    int         btn_n;
    bool        btn_ids;     // reports start with an id byte
};

#define USB_MAX_INTR_EPS   4

// mass-storage class bulk-only transport (bot) constants
#define USB_MSC_CLASS      0x08
#define USB_MSC_PROTO_BOT  0x50
#define USB_MSC_REQ_RESET  0xFF   // bulk-only mass storage reset
#define USB_MSC_REQ_GETLUN 0xFE   // get max lun
#define USB_CBW_SIG        0x43425355u   // "USBC"
#define USB_CSW_SIG        0x53425355u   // "USBS"
// bounce buffer for bulk data stages: 32kb aligned to 32kb so a single normal
// trb never crosses a 64kb boundary (xhci data-buffer rule)
#define USB_BULK_BOUNCE    32768

#define USB_MAX_DEVICES    32
#define USB_MAX_PORTS      32   // the pch xhci controller has 26 ports.

// transfer ring length (in trbs) for ep0 and interrupt endpoints
#define USB_RING_TRBS      64
// the event ring has its own length, one page: an async audio feedback endpoint alone
// completes every ms, so 64 entries filled in 64 ms without a poll
#define USB_EVENT_TRBS     256
#define TRB_HOST_CTRL_EVT  37
// largest hid boot report we re-arm a buffer for
#define USB_HID_REPORT_MAX 64

struct xHCI_TRB {
    uint64_t parameter;
    uint32_t status;
    uint32_t control;
} __attribute__((packed));

struct USBDeviceDescriptor {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t bcdUSB;
    uint8_t  bDeviceClass;
    uint8_t  bDeviceSubClass;
    uint8_t  bDeviceProtocol;
    uint8_t  bMaxPacketSize0;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice;
    uint8_t  iManufacturer;
    uint8_t  iProduct;
    uint8_t  iSerialNumber;
    uint8_t  bNumConfigurations;
} __attribute__((packed));

struct USBDeviceInfo {
    bool     connected;
    uint8_t  port;
    uint8_t  slot;
    uint8_t  speed;
    uint16_t vendor_id;
    uint16_t product_id;
    uint8_t  dev_class;
    uint8_t  dev_subclass;
    char     manufacturer[32];
    char     product[32];
};

// per-slot runtime state needed for control + interrupt transfers.
// allocated lazily during enumeration; one entry per devices[] index so the
// poll dispatcher and hot-plug teardown can recover everything by index.
struct USBDeviceRuntime {
    bool        in_use;
    uint8_t     slot;
    uint8_t     port;              // root hub port, 0 based
    uint8_t     speed;
    uint8_t     hid_type;          // USB_HID_KEYBOARD / _MOUSE / _NONE

    // topology: devices live on a root port or behind a hub port. route is the
    // xhci route string (one 4 bit hub port nibble per tier), depth 1 = root
    // port, parent is the runtime index of the parent hub (0xff = root).
    uint8_t     depth;
    uint8_t     parent;
    uint8_t     parent_port;       // 1 based port on the parent hub
    uint32_t    route;
    uint8_t     tt_hub_slot;       // transaction translator hub slot id, 0 = none
    uint8_t     tt_port;           // 1 based port on the tt hub
    bool        tt_mtt;            // multi-tt hub: mtt bit in the slot context

    // hub state (valid while is_hub)
    bool        is_hub;
    bool        hub_ss;            // superspeed hub (usb 3 protocol)
    bool        hub_multi_tt;
    uint8_t     hub_ports;
    uint8_t     hub_ttt;           // tt think time index 0..3
    uint16_t    hub_chars;         // wHubCharacteristics
    uint16_t    hub_pwr_good;      // bPwrOn2PwrGood, in 2 ms units
    uint32_t    hub_pending;       // bitmap of ports with a pending change, bit n = port n
    bool        hub_hub_status;    // the hub itself has a status change pending
    bool        hub_dirty;         // needs a service pass in PollOne
    uint32_t    hub_next_poll;     // ms of the next fallback port scan
    uint8_t     hub_fail[32];      // consecutive failed bring-ups per port, stops retrying

    // device context (output) + input context (for address/config commands).
    // xhci writes the device context; we own the input context. each is a
    // 4 kb page so a 64-byte-context controller and the dcbaa entry are happy.
    uint8_t*    device_ctx;
    uint8_t*    input_ctx;

    // ep0 (control) transfer ring.
    xHCI_TRB*   ep0_ring;
    int         ep0_idx;
    bool        ep0_cycle;

    // interrupt-in transfer ring + its completion buffer.
    // one entry per hid interface or hub status endpoint.
    UsbIntrEp   intr[USB_MAX_INTR_EPS];
    uint8_t     n_intr;

    // bulk in/out endpoint state for mass-storage (bot) devices. rings are
    // allocated only when the config descriptor exposes a bulk pair.
    xHCI_TRB*   bulk_in_ring;
    int         bulk_in_idx;
    bool        bulk_in_cycle;
    xHCI_TRB*   bulk_out_ring;
    int         bulk_out_idx;
    bool        bulk_out_cycle;
    uint8_t     bulk_in_ep;        // endpoint address (0x8N)
    uint8_t     bulk_out_ep;       // endpoint address (0x0N)
    uint8_t     bulk_in_dci;       // xhci dci: in ep N -> 2N+1
    uint8_t     bulk_out_dci;      // xhci dci: out ep N -> 2N
    uint16_t    bulk_in_mps;
    uint16_t    bulk_out_mps;
    uint8_t     bulk_in_burst;     // superspeed bMaxBurst from the ep companion
    uint8_t     bulk_out_burst;
    uint8_t*    bulk_bounce;       // 32kb/32kb-aligned dma bounce buffer

    // bot / scsi state (valid when is_msd)
    bool        is_msd;
    bool        msd_ready;         // inquiry + read-capacity succeeded
    uint8_t     msd_iface;         // interface number for the bot class requests
    uint8_t     msd_lun;
    uint32_t    msd_tag;           // cbw tag counter
    uint64_t    msd_blocks;        // total lba count from read capacity
    uint32_t    msd_block_size;    // bytes per lba
    // some bridges answer with a csw signature that is not "USBS"; linux learns
    // the first one and only checks consistency afterwards.
    uint32_t    msd_csw_sig;
    bool        msd_csw_sig_ok;
    char        bd_name[8];        // block registry name ("sda") when registered

    // usb audio: set while parsing the first 256 bytes of the config when an
    // audio-class interface is seen (the audio driver then does its own full
    // descriptor read). isoch endpoint state is owned by IsoOpen/IsoClose.
    bool        has_audio;
    bool        has_video;          // an interface declares usb video class 0x0e
    xHCI_TRB*   iso_ring;          // USB_ISO_RING_TRBS trbs, last one is the link
    int         iso_idx;           // next trb to fill
    bool        iso_cycle;
    uint8_t     iso_dci;           // 0 = no isoch endpoint configured
    uint8_t     iso_ep_addr;
    // explicit feedback endpoint of an asynchronous sink (uac2 5.12.4.2). it is
    // a second isoch endpoint, IN, with its own ring and buffers.
    xHCI_TRB*   iso_fb_ring;       // kept across close, freed with the device
    int         iso_fb_idx;
    bool        iso_fb_cycle;
    uint8_t     iso_fb_dci;        // 0 = no feedback endpoint configured
    uint8_t     iso_fb_ep_addr;
    uint8_t     cfg_value;         // configuration last selected with SET_CONFIGURATION, 0 = none
};

// isoch transfer ring: one page = 256 trbs (255 usable + link)
#define USB_ISO_RING_TRBS  256
#define TRB_ISOCH          5
#define TRB_ISO_SIA        (1u << 31)   // start isoch asap
#define USB_MAX_CTL        4            // xhci controllers driven at once

// this holds everything one xhci controller owns. one of these lives per
// controller, and USB::S points at the one being operated on. controller 0 is the
// main one with most root ports; extra controllers are brought up after it and polled in turn.
struct XhciState {
    bool x_detected;
    volatile uint8_t* x_bar0;
    uint32_t x_cap_length;
    uint32_t x_max_ports;
    uint32_t x_max_slots;
    USBDeviceInfo x_devices[USB_MAX_DEVICES];
    USBDeviceRuntime x_runtime[USB_MAX_DEVICES];
    int x_device_count;
    uint32_t x_ctx_stride;
    volatile uint8_t* x_erst_erdp_seg;
    xHCI_TRB* x_cmd_ring;
    xHCI_TRB* x_event_ring;
    uint64_t* x_dcbaa;
    int x_cmd_ring_idx;
    bool x_cmd_cycle;
    int x_event_ring_idx;
    bool x_event_ccs;
    // pci identity, for logs
    uint8_t  pci_bus, pci_dev, pci_func;
    uint16_t pci_vid, pci_did;
    uint32_t intr_done[USB_MAX_DEVICES];   // interrupt-in transfers that completed (kbdiag)
    uint32_t intr_err[USB_MAX_DEVICES];
    uint32_t root_pending;                 // root ports with a status change seen inside a wait
};

// one gpt entry read off a usb disk, for the write guard and the self test
struct UsbMsdPart {
    uint64_t start_lba;
    uint64_t end_lba;      // inclusive
    char     name[37];     // gpt utf-16le name as ascii, empty when unnamed
};

// what the usb audio class driver needs to know about one isoch endpoint
struct UsbIsoParams {
    uint8_t  ep_addr;          // 0x0N = out
    uint16_t max_packet;       // wMaxPacketSize bits 10:0
    uint8_t  burst;            // hs: additional transactions per uframe; ss: bMaxBurst
    uint8_t  mult;             // ss companion mult
    uint8_t  b_interval;       // raw bInterval
    uint32_t bytes_per_interval; // max esit payload
    uint32_t avg_bytes;        // typical td length
    // optional explicit feedback endpoint (isoch IN); 0 = none. the driver
    // falls back to open loop when the controller refuses it.
    uint8_t  fb_ep_addr;
    uint16_t fb_max_packet;
    uint8_t  fb_b_interval;
};

class USB {
public:
    static bool Init();
    static bool IsDetected();
    static int  GetPortCount();
    static int  GetDeviceCount();

    // port operations
    static bool IsPortConnected(int port);
    static uint8_t GetPortSpeed(int port);
    static bool ResetPort(int port);
    static const char* SpeedName(uint8_t speed);

    // device operations
    static const USBDeviceInfo* GetDevice(int index);
    static bool EnumerateDevices();

    // control transfers
    static bool ControlTransfer(int device, uint8_t bmRequestType, uint8_t bRequest,
                                uint16_t wValue, uint16_t wIndex, uint16_t wLength,
                                void* data);

    // bulk transfers. endpoint is the usb endpoint ADDRESS (0x8N = in, 0x0N =
    // out) and must match one of the device's configured bulk endpoints.
    // synchronous: builds a normal trb, rings the doorbell and waits for the
    // transfer event. out_transferred (optional) reports the actual byte
    // count (short packets are legal on bulk-in).
    static bool BulkRead(int device, uint8_t endpoint, void* buffer, int length,
                         int* out_transferred = nullptr);
    static bool BulkWrite(int device, uint8_t endpoint, const void* buffer, int length);

    // mass-storage (bulk-only transport, scsi) - populated automatically when
    // a class-08 protocol-50 interface is configured during enumeration. a
    // usb stick shows up here as a readable block device.
    static int      MsdFirstDevice();            // first ready msd index or -1
    static bool     MsdIsReady(int device);
    static uint64_t MsdBlocks(int device);       // capacity in lbas
    static uint32_t MsdBlockSize(int device);    // bytes per lba
    static bool     MsdRead(int device, uint64_t lba, uint32_t count, void* buf);
    // the stick's KURONO partition (the usb write window), for a BlockDev ctx
    static bool     MsdKuronoWindow(int gid, uint64_t* lo, uint64_t* end);
    static bool     MsdWrite(int device, uint64_t lba, uint32_t count, const void* buf);
    // BlockDev::Init wipes the disk registry at the block-layer step; put the
    // usb disks an early live-stick boot already brought up back in it.
    static void     ReRegisterBlockDevs();
    // live usb stick: the ONE partition of the ONE disk that may be written
    // while kurono.liveusb is on; every other usb write is refused.
    static void     SetLiveWindow(int gid, uint64_t lo, uint64_t end);
    static bool     WaitingForStick();   // a stick keeps a transfer waiting right now: slow, not frozen
    static void     ClearLiveWindow();
    // the one range one install may write outside Kurono: the shared ESP
    // (installer_disk.cpp). gid = controller * USB_MAX_DEVICES + device, the same
    // key the other-systems table and the guard window use. end <= lo clears.
    static void     SetEspWindow(int gid, uint64_t lo, uint64_t end);
    // rescan the other-systems table after a gpt repair
    static void     RescanForeign(int gid);

    // hid interrupt polling - call periodically (e.g. from the input poll
    // loop, ~1 khz) to drain transfer-completion + port-change events and
    // dispatch reports to the keyboard / mouse drivers.
    static void SetEventRingTrbs(int n);   // kurono.usb.evring=64
    // plug-in work (enumeration, hub scans, audio start) on its own kernel process, which
    // gives the input lock back while it waits. kurono.usb.hotplugthread=0
    static void StartHotplug(uint32_t pid, void (*yield)());
    static bool HotplugOn();
    static void ExpectHotplug();   // before the input process starts
    static bool InHotplug();
    static void ServiceHotplug();      // input lock held
    static void DrainForeign();
    static void PollHID();
    // polling cadence diagnostic for the off/on stress test
    static void ResetPollGap();
    static uint32_t PollGapMaxMs();
    // system/suspend.cpp: every device goes, the controllers halt; after the wake they are found again
    static void SleepStop();
    static void SleepStart();

    // kurono.usbwd=0 turns the interrupt-endpoint re-arm watchdog off; kurono.usbwdtest=1 forces one
    // keyboard/mouse endpoint to armed=0 a few seconds in, to prove the watchdog recovers it.
    static void SetIntrWatchdog(bool on, bool test);

    // native usb hid input toggle (settings -> devices). when off, enumerated
    // usb keyboards/mice/tablets still stay alive but their reports are not
    // forwarded to the input stack, so the ps/2 path takes over.
    static void SetHIDInputEnabled(bool on);
    static void SetKeyboardLeds(bool num, bool caps, bool scroll);   // sent from the input poll
    static bool IsHIDInputEnabled();

    static void DumpInfo(char* out, int max_len);

    // more than one controller + the usb audio class driver's view
    // a gid names a device on any controller: controller * USB_MAX_DEVICES + index.
    static int  ControllerCount();
    static bool GidValid(int gid);
    // one serialiser for the shared controller pointer S, event ring and
    // synchronous transfers: recursive for the owning task, try for PollHID
    static void IoLock();
    static void IoUnlock();
    static bool IoTryLock();
    static uint32_t IoReleaseAll();
    static void IoRestore(uint32_t depth);
    static const USBDeviceInfo*    GidInfo(int gid);
    static const USBDeviceRuntime* GidRuntime(int gid);
    // control transfer on a gid; a stalled control pipe is recovered (reset
    // endpoint + set tr dequeue) so one unsupported request cannot kill ep0.
    static bool GidControl(int gid, uint8_t bmRequestType, uint8_t bRequest,
                           uint16_t wValue, uint16_t wIndex, uint16_t wLength, void* data);
    static bool GidControlEx(int gid, uint8_t bmRequestType, uint8_t bRequest,
                             uint16_t wValue, uint16_t wIndex, uint16_t wLength, void* data,
                             uint32_t timeout_ms, bool* timed_out);
    // fetch configuration descriptor number `index` (whole block, up to cap bytes)
    static bool GidGetConfig(int gid, int index, uint8_t* buf, int cap, int* out_len);
    static bool GidGetConfigEx(int gid, int index, uint8_t* buf, int cap, int* out_len,
                               uint32_t timeout_ms, bool* timed_out);
    // deconfigure the slot's endpoints (hid interrupt etc) then SET_CONFIGURATION
    static bool GidSetConfig(int gid, uint8_t config_value);
    static bool GidSetConfigEx(int gid, uint8_t config_value, uint32_t timeout_ms, bool* timed_out);
    // isoch endpoint: allocate ring + endpoint context and Configure Endpoint.
    // out_period_us is the service interval. IsoClose drops it again.
    static bool IsoOpen(int gid, const UsbIsoParams& p, uint32_t* out_period_us);
    static void IsoClose(int gid);
    // queue ONE isoch td (single trb, sia set) of len bytes at data (identity
    // mapped, must not cross a 64k boundary). false when the ring is full.
    static bool IsoQueue(int gid, const void* data, uint32_t len, bool ioc);
    static void IsoKick(int gid);                       // ring the endpoint doorbell
    static uint32_t IsoEpState(int gid);                // endpoint context state 0..4
    static bool IsoRecover(int gid);                    // reset + set tr dequeue after an error
    // the feedback endpoint (opened by IsoOpen when p.fb_ep_addr is set)
    static bool IsoQueueFb(int gid, const void* data, uint32_t len, bool ioc);
    static void IsoKickFb(int gid);
    static uint32_t IsoEpStateFb(int gid);
    static bool IsoRecoverFb(int gid);
    // callbacks into the audio driver: isoch transfer events (from PollHID) and
    // attach/detach of a device that has an audio interface.
    typedef void (*IsoEventFn)(int gid, uint64_t trb_ptr, uint8_t cc, uint32_t residual);
    typedef void (*AudioAttachFn)(int gid, bool attach);
    typedef void (*AudioServiceFn)();
    static void SetAudioHooks(IsoEventFn ev, AudioAttachFn att, AudioServiceFn svc);

    // hid report-layout parser self test (kurono.usbtest=1): boot keyboard,
    // absolute tablet and a report-id high-dpi mouse.
    static bool SelfTest();
    static void SelfTestThreadsEntry();   // kurono.usbtest2=1 two-task lock test
    static void TestSetControlData(int ctl, int idx, const uint8_t* data, int len);   // test hook
    static void TestClearControlData(int ctl, int idx);                               // test hook

    // mass-storage end to end self test (kurono.usbmsdtest=1): gpt scan, both
    // fat32 partitions, and the write guard on the kurono window.
    static bool MsdSelfTest();

    // one-shot [kbdiag] line group: usb keyboards bound + interrupt completions
    static void LogKbDiag();
    // [usbports] every controller, every port, raw portsc, even when empty
    static void LogAllPorts();

private:
    static XhciState* S;                       // controller being operated on
    static XhciState  g_xs[USB_MAX_CTL];
    static int        g_nctl;
    static bool BringUp(uint8_t bus, uint8_t dev, uint8_t func, uint32_t bar_lo, uint32_t bar_hi,
                        uint32_t ports, bool secondary);
    static void PollOne(int ctl);
    static void ProbeSecondaries();
    friend class UsbBridge;                    // usb_bridge.cpp drives one device
    static void UseController(int ctl);
    static int  GidCtl(int gid) { return gid / USB_MAX_DEVICES; }
    static int  GidIdx(int gid) { return gid % USB_MAX_DEVICES; }
    static bool RecoverEp(int idx, uint8_t dci, xHCI_TRB* ring, int ring_idx, bool cycle);
    static void ForeignEvent(const xHCI_TRB& ev);   // a transfer event nobody waited for

    static uint32_t ReadCap(uint32_t offset);
    static uint32_t ReadOp(uint32_t offset);
    static void WriteOp(uint32_t offset, uint32_t val);
    static uint32_t ReadPort(int port);
    static void WritePort(int port, uint32_t val);
    static uint32_t ReadRuntime(uint32_t offset);
    static void WriteRuntime(uint32_t offset, uint32_t val);
    static void WriteRuntime64(uint32_t offset, uint64_t val);
    static void WriteDoorbell(int slot, uint32_t val);

    static bool Reset();
    static bool WaitReady(int timeout_ms);
    static bool SubmitCommand(xHCI_TRB* cmd, xHCI_TRB* result);
    static bool SubmitCommandTimeout(xHCI_TRB* cmd, xHCI_TRB* result, uint32_t timeout_ms);
    static bool PollEventRing(xHCI_TRB* result, int timeout);
    static void UpdateERDP();   // advance dequeue ptr after consuming events

    // enumeration / configuration helpers
    static bool AddressDevice(int idx);
    static bool ConfigureDevice(int idx, const uint8_t* dev_desc);
    static bool EnumerateDeviceAt(int root_port, uint32_t route, uint8_t depth,
                                  uint8_t parent, uint8_t parent_port, uint8_t speed);
    static bool EnumeratePort(int port);
    static void TeardownDevice(int idx);

    // hub class (usb 2.0 chapter 11)
    static bool HubStart(int idx);
    static bool HubReadDescriptor(int idx, const USBDeviceDescriptor* dd);
    static bool HubGetPortStatus(int idx, uint8_t port, uint16_t* status, uint16_t* change);
    static bool HubSetPortFeature(int idx, uint8_t port, uint16_t feature);
    static bool HubClearPortFeature(int idx, uint8_t port, uint16_t feature);
    static bool HubResetPort(int idx, uint8_t port, uint8_t* out_speed);
    static bool HubPortBringup(int idx, uint8_t port, uint16_t status);
    static void HubPortChanged(int idx, uint8_t port);
    static void HubServiceOne(int idx);
    static void ServiceHubs();
    static void DispatchHubReport(int idx, int epi, const uint8_t* report, int len);
    static void HubClearTt(int idx, uint8_t ep_addr, uint8_t xfer_type);
    static int  FindHubChild(int hubidx, uint8_t port);
    static int  FindRootDeviceByPort(uint8_t port);

    static int  FindDeviceBySlot(uint8_t slot);

    // ep0 control + interrupt transfer-ring primitives
    static bool ControlTransferEP(int idx, uint8_t bmRequestType, uint8_t bRequest,
                                  uint16_t wValue, uint16_t wIndex, uint16_t wLength,
                                  void* data);
    // queue a control transfer on ep0 without waiting (bridge uses it so a
    // slow dongle never stalls the input loop).
    static bool ControlEnqueue(int idx, uint8_t bmRequestType, uint8_t bRequest,
                               uint16_t wValue, uint16_t wIndex, uint16_t wLength,
                               void* data, uint64_t* trbs, int* ntrbs);
    static void RecoverControl(int gid);   // reset endpoint then set tr deque
    static void StopControl(int gid);      // stop a running ep0 then set tr deque
    static bool ControlTransferEPTimeout(int idx, uint8_t bmRequestType, uint8_t bRequest,
                                         uint16_t wValue, uint16_t wIndex, uint16_t wLength,
                                         void* data, uint32_t timeout_ms, bool* timed_out);
    static void ArmIntrEp(int idx, int epi);
    static void IntrWatchdog(int ctl);   // re-arm an unarmed keyboard/mouse endpoint after ~200 ms
    static void ArmAllInterrupts(int idx);
    static void NotePortStatus(const xHCI_TRB& ev);
    static void ServiceRootPorts();
    static int  FindIntrEp(int idx, uint8_t ep_id);
    static void HandleIntrCompletion(int idx, int epi, uint8_t cc, uint32_t residual);
    static void DispatchHidReport(int idx, int epi, const uint8_t* report, int len);
    static bool ParseHidLayout(const uint8_t* rpt, int len, UsbHidLayout* out, int* out_n);

    // bulk / mass-storage internals
    static bool BulkTransferEP(int idx, bool dir_in, void* data, int len,
                               int* out_transferred);
    static bool MsdCommand(int idx, const uint8_t* cb, int cb_len, bool dir_in,
                           void* data, uint32_t data_len, uint32_t* out_residue);
    static bool MsdInit(int idx);
    static bool MsdRecover(int idx);            // bot reset + clear bulk halts
    static bool MsdReadCapacity(int idx);       // read capacity(10), fall back to (16)
    static bool MsdRequestSense(int idx, uint8_t* key, uint8_t* asc, uint8_t* ascq);
    static bool MsdReadBytes(int idx, uint64_t off, uint32_t len, void* buf);
    static int  MsdGptScan(int idx, UsbMsdPart* out, int max);
    static bool MsdFindKuronoWindow(int idx);   // usb write guard window
    // ForeignParts read callback: ctx is the gid, read on that device's own controller
    static bool MsdFtRead(void* ctx, uint64_t lba, uint32_t count, void* buf);
    static void MsdRegisterBlockDev(int idx);
    static void MsdUnregisterBlockDev(int idx);

    // input-context accessors: stride-correct pointers into input_ctx
    static uint32_t* InputControlCtx(int idx);   // input control context
    static uint32_t* SlotCtx(int idx);           // slot context within input_ctx
    static uint32_t* EndpointCtx(int idx, int dci); // endpoint context for dci
};

struct UsbIoGuard {
    UsbIoGuard() { USB::IoLock(); }
    ~UsbIoGuard() { USB::IoUnlock(); }
    UsbIoGuard(const UsbIoGuard&) = delete;
    UsbIoGuard& operator=(const UsbIoGuard&) = delete;
};
// end of file.
