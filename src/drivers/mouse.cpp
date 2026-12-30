#include "../system/suspend.h"
#include "mouse.h"
#include "keyboard.h"
#include "../kernel/kimage.h"   // KernelPhysOf
#include "hwinfo.h"   // input event counters for the boot log
#include "graphics.h"
#include "outputs.h"   // multi-monitor cursor travel
#include "intel_accel.h"   // hardware cursor plane, kurono.igpu.accel=1
#include "serial.h"
#include "../proc/spinlock.h"
#include "../proc/scheduler.h"
#include "timer.h"
#include "../proc/kernel_processes.h"   // InputPoke
#include "../ui/frame_pacer.h"            // report times
#include "../ui/pointer_smooth.h"
#include "../ui/gui.h"
#include "../kernel/pci.h"
#include "../kernel/time.h"
#include "../ui/ui_diag.h"
#include "../ui/magnifier.h"   // the zoom present paints the sharp arrow

int Mouse::mx, Mouse::my, Mouse::lastx, Mouse::lasty;
bool Mouse::auto_draw = true;
uint8_t Mouse::pkt[8];
uint8_t Mouse::pkt_i;
bool Mouse::left_down = false;
bool Mouse::right_clicked = false;
uint8_t Mouse::buttons = 0;
uint8_t Mouse::prev_buttons = 0;
uint8_t Mouse::packet_len = 3;
bool Mouse::has_scroll = false;
bool Mouse::has_xbuttons = false;
bool Mouse::cursor_visible = true;
uint16_t Mouse::speed_mul = 1;
bool Mouse::invert_scroll = false;
bool Mouse::tap_to_click = false;
bool Mouse::two_finger_scroll = true;
bool Mouse::edge_scroll = false;
uint8_t Mouse::palm_threshold = 5;
uint16_t Mouse::accel_mul = 1;
uint8_t Mouse::deadzone_px = 0;
uint16_t Mouse::sensitivity_mul = 1;
bool Mouse::natural_scroll = false;
uint8_t Mouse::map_left = 0x01;
uint8_t Mouse::map_right = 0x02;
uint8_t Mouse::map_middle = 0x04;
uint8_t Mouse::map_x1 = 0x10;
uint8_t Mouse::map_x2 = 0x20;
Mouse::DeviceType Mouse::device_type = DevUnknown;
bool Mouse::abs_mode = false;
uint8_t Mouse::abs_proto = 0;
int Mouse::last_absx = 0;
int Mouse::last_absy = 0;
int Mouse::abs_maxx = 0;
int Mouse::abs_maxy = 0;
int Mouse::scroll_rest = 0;
Mouse::Event Mouse::events[256];
uint16_t Mouse::ev_head = 0;
uint16_t Mouse::ev_tail = 0;

// Sub-pixel accumulation for slow movements. 8.8 fixed point. Slow physical
// motion that produces sub-1 pixel deltas after acceleration still moves the
// cursor over multiple frames instead of dropping to zero.
static int32_t subpixel_x_q8 = 0;
static int32_t subpixel_y_q8 = 0;
static bool smooth_inited = false;

// Pointer acceleration curve. Piecewise linear with a small dead-zone so a
// resting hand does not jitter the pointer. After the dead-zone, gain ramps
// from 1.0x up to ACCEL_MAX_GAIN at ACCEL_FAST_THRESHOLD device units / poll.
static constexpr int32_t ACCEL_DEADZONE = 1;        // device units
static constexpr int32_t ACCEL_FAST_THRESHOLD = 24; // device units / packet
static constexpr int32_t ACCEL_MAX_GAIN_Q8 = 640;   // 2.5x in Q8
static constexpr int32_t ACCEL_BASE_GAIN_Q8 = 256;  // 1.0x

// raw mode: 1:1 mapping, no dead-zone, no acceleration. used for precise
// synthetic input (automated ui testing) and as an accessibility option for
// users who dislike pointer acceleration. toggled via kurono.mouse.raw=1.
static bool g_raw_mouse = false;
void Mouse::SetRawMode(bool enable) { g_raw_mouse = enable; }

static inline int32_t apply_pointer_accel_q8(int32_t v) {
    if (v == 0) return 0;
    if (g_raw_mouse) return v << 8;  // exact 1:1 in q8, no accel/deadzone
    int32_t mag = v < 0 ? -v : v;
    if (mag <= ACCEL_DEADZONE) return 0;
    int32_t adj = mag - ACCEL_DEADZONE;
    int32_t gain;
    if (adj >= ACCEL_FAST_THRESHOLD) {
        gain = ACCEL_MAX_GAIN_Q8;
    } else {
        gain = ACCEL_BASE_GAIN_Q8 +
               ((ACCEL_MAX_GAIN_Q8 - ACCEL_BASE_GAIN_Q8) * adj) /
               ACCEL_FAST_THRESHOLD;
    }
    int32_t scaled = adj * gain;       // Q8 result, fits comfortably in int32
    return (v < 0) ? -scaled : scaled; // Q8
}

// Pending coalesced motion delivered to the event ring at end of Poll().
static int32_t pending_motion_dx = 0;
static int32_t pending_motion_dy = 0;
static int32_t pending_wheel_dz = 0;
static bool pending_motion_dirty = false;

// enhanced variables
static bool raw_input_enabled = false;
static bool high_precision_enabled = false;
static uint16_t dpi_scale_x = 800;
static uint16_t dpi_scale_y = 800;
static uint8_t acceleration_curve = 1; // quadratic
static uint8_t scroll_precision = 3;
static uint16_t polling_rate_hz = 125;
static uint8_t smoothing_level = 2;
static bool three_finger_scroll = false;
static bool four_finger_gestures = false;
static bool pinch_zoom_enabled = false;
static bool rotate_gesture_enabled = false;
static uint32_t device_capabilities = 0;
static uint16_t dpi_profiles[5] = {400, 800, 1600, 3200, 6400};
static uint8_t current_dpi_profile = 1;
static Mouse::PerformanceStats perf_stats = {0};
static bool ps2_poll_enabled = false;

namespace {
constexpr uint8_t PS2_PACKET_START_BIT = 0x08;
constexpr uint8_t PS2_RET_BAT = 0xAA;
constexpr uint8_t PS2_RET_ACK = 0xFA;
constexpr uint8_t PS2_RET_NAK = 0xFE;
constexpr uint8_t PS2_RET_ERR = 0xFC;
constexpr uint8_t PS2_ID_STANDARD = 0x00;
constexpr uint8_t PS2_ID_INTELLIMOUSE = 0x03;
constexpr uint8_t PS2_ID_EXPLORER = 0x04;
constexpr uint8_t PS2_CMD_RESET = 0xFF;
constexpr uint8_t PS2_CMD_SET_DEFAULTS = 0xF6;
constexpr uint8_t PS2_CMD_DISABLE_STREAM = 0xF5;
constexpr uint8_t PS2_CMD_ENABLE_STREAM = 0xF4;
constexpr uint8_t PS2_CMD_SET_SAMPLE_RATE = 0xF3;
constexpr uint8_t PS2_CMD_GET_ID = 0xF2;
constexpr int DEFAULT_MOUSE_POLL_LIMIT = 100;
constexpr int VBOX_MOUSE_POLL_LIMIT = 256;
constexpr int VBOX_PACKET_COALESCE_SPINS = 64;
constexpr uint32_t CPUID_HYPERVISOR_BIT = (1u << 31);

// VirtualBox VMMDev
constexpr uint16_t VBOX_PCI_VENDOR_ID = 0x80EE;
constexpr uint16_t VBOX_VMMDEV_DEVICE_ID = 0xCAFE;
constexpr uint32_t VBOX_VMMDEV_REQUEST_VERSION = 0x10001;
constexpr uint32_t VBOX_VMMDEV_PORT_OFF_REQUEST = 0;
constexpr uint32_t VBOX_VMMDEV_REQ_REPORT_GUEST_INFO  = 50;
constexpr uint32_t VBOX_VMMDEV_REQ_REPORT_GUEST_INFO2 = 58;
constexpr uint32_t VBOX_VMMDEV_REQ_REPORT_GUEST_CAPS  = 55;
constexpr uint32_t VBOX_VMMDEV_REQ_GET_MOUSE_STATUS_EX = 223;
constexpr uint32_t VBOX_VMMDEV_REQ_SET_MOUSE_STATUS = 2;
constexpr uint32_t VBOX_VMMDEV_GUEST_INTERFACE_VERSION = 0x00010004;
constexpr uint32_t VBOX_VMMDEV_GUEST_OS_TYPE_UNKNOWN = 0;
constexpr uint32_t VBOX_VMMDEV_MOUSE_GUEST_CAN_ABSOLUTE = (1u << 0);
constexpr uint32_t VBOX_VMMDEV_MOUSE_NEW_PROTOCOL = (1u << 4);
constexpr uint32_t VBOX_VMMDEV_MOUSE_GUEST_NEEDS_HOST_CURSOR = (1u << 2);
constexpr uint32_t VBOX_VMMDEV_MOUSE_HOST_WANTS_ABSOLUTE = (1u << 1);
constexpr uint32_t VBOX_VMMDEV_MOUSE_HOST_HAS_ABS_DEV = (1u << 6);
constexpr uint32_t VBOX_VMMDEV_MOUSE_BUTTON_LEFT = (1u << 0);
constexpr uint32_t VBOX_VMMDEV_MOUSE_BUTTON_RIGHT = (1u << 1);
constexpr uint32_t VBOX_VMMDEV_MOUSE_BUTTON_MIDDLE = (1u << 2);
constexpr uint32_t VBOX_VMMDEV_MOUSE_BUTTON_X1 = (1u << 3);
constexpr uint32_t VBOX_VMMDEV_MOUSE_BUTTON_X2 = (1u << 4);
constexpr int32_t VBOX_VMMDEV_MOUSE_RANGE_MAX = 0xFFFF;

// VMware backdoor (vmmouse)
constexpr uint32_t VMWARE_BDOOR_MAGIC = 0x564D5868u; // 'VMXh'
constexpr uint16_t VMWARE_BDOOR_PORT  = 0x5658;
constexpr uint16_t VMWARE_CMD_GETVERSION         = 10;
constexpr uint16_t VMWARE_CMD_ABSPOINTER_DATA    = 39;
constexpr uint16_t VMWARE_CMD_ABSPOINTER_STATUS  = 40;
constexpr uint16_t VMWARE_CMD_ABSPOINTER_COMMAND = 41;
constexpr uint16_t VMWARE_CMD_ABSPOINTER_RESTRICT = 86;
constexpr uint32_t VMWARE_VMMOUSE_CMD_ENABLE = 0x45414552u;
constexpr uint32_t VMWARE_VMMOUSE_CMD_DISABLE = 0x000000F5u;
constexpr uint32_t VMWARE_VMMOUSE_CMD_REQUEST_RELATIVE = 0x4C455252u;
constexpr uint32_t VMWARE_VMMOUSE_CMD_REQUEST_ABSOLUTE = 0x53424152u;
constexpr uint32_t VMWARE_ABSPOINTER_STATUS_ERROR = 0xFFFF0000u;
constexpr uint32_t VMWARE_VERSION_ID = 0x3442554Au;
constexpr uint32_t VMWARE_RELATIVE_PACKET = 0x00010000u;
constexpr uint32_t VMWARE_RESTRICT_CPL0 = 0x01u;
constexpr uint32_t VMWARE_BTN_LEFT   = 0x20;
constexpr uint32_t VMWARE_BTN_RIGHT  = 0x10;
constexpr uint32_t VMWARE_BTN_MIDDLE = 0x08;
constexpr int32_t  VMWARE_RANGE_MAX = 0xFFFF;

enum HypervisorKind : uint8_t { HYP_NONE = 0, HYP_VBOX = 1, HYP_VMWARE = 2 };

bool virtualbox_compat_mode = false;          // alias used by PS/2 packet coalescing path
HypervisorKind detected_hypervisor = HYP_NONE;

// VBox state
bool vbox_vmmdev_available = false;
bool vbox_absolute_mode = false;
uint16_t vbox_vmmdev_port = 0;
uint32_t vbox_mouse_features = 0;
bool vbox_guest_info_reported = false;
// Last raw absolute coordinates the host reported (in 0..0xFFFF VMMDev space).
// We use 0xFFFFFFFF as "no prior sample" sentinel so we can ignore the host's
// initial 0,0 read-back before the user has actually moved their pointer into
// the VM window - without this the cursor warps to top-left whenever absolute
// mode flips active.
uint32_t vbox_last_raw_x = 0xFFFFFFFFu;
uint32_t vbox_last_raw_y = 0xFFFFFFFFu;
uint32_t vbox_last_raw_buttons = 0xFFFFFFFFu;
bool vbox_waiting_for_live_absolute_sample = true;

// VMware state
bool vmware_available = false;
bool vmware_absolute_mode = false;
uint32_t vmware_version = 0;
uint32_t vmware_last_raw_x = 0xFFFFFFFFu;
uint32_t vmware_last_raw_y = 0xFFFFFFFFu;
uint32_t vmware_last_raw_buttons = 0xFFFFFFFFu;

struct VBoxVMMDevRequestHeader {
    uint32_t size;
    uint32_t version;
    uint32_t request_type;
    int32_t rc;
    uint32_t reserved1;
    uint32_t requestor;
} __attribute__((packed));

struct VBoxVMMDevMouseStatusRequest {
    VBoxVMMDevRequestHeader header;
    uint32_t mouse_features;
    int32_t pointer_x;
    int32_t pointer_y;
} __attribute__((packed));

struct VBoxVMMDevMouseStatusExRequest {
    VBoxVMMDevRequestHeader header;
    uint32_t mouse_features;
    int32_t pointer_x;
    int32_t pointer_y;
    int32_t dz;
    int32_t dw;
    uint32_t buttons;
} __attribute__((packed));

struct VBoxVMMDevReportGuestInfoRequest {
    VBoxVMMDevRequestHeader header;
    uint32_t interface_version;
    uint32_t os_type;
} __attribute__((packed));

struct VBoxVMMDevReportGuestInfo2Request {
    VBoxVMMDevRequestHeader header;
    uint32_t additions_major;
    uint32_t additions_minor;
    uint32_t additions_build;
    uint32_t additions_revision;
    uint32_t additions_features;
    char     name[128];
} __attribute__((packed));

struct VBoxVMMDevReportGuestCapsRequest {
    VBoxVMMDevRequestHeader header;
    uint32_t caps;
} __attribute__((packed));

VBoxVMMDevMouseStatusRequest vbox_set_mouse_status_request = {};
VBoxVMMDevMouseStatusExRequest vbox_get_mouse_status_request = {};
VBoxVMMDevReportGuestInfoRequest vbox_report_guest_info_request = {};
VBoxVMMDevReportGuestInfo2Request vbox_report_guest_info2_request = {};
VBoxVMMDevReportGuestCapsRequest vbox_report_guest_caps_request = {};

struct VMwareBdoorRegs {
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;
};

static inline void vmware_bdoor(VMwareBdoorRegs& r) {
    asm volatile("inl %%dx, %%eax"
                 : "+a"(r.eax), "+b"(r.ebx), "+c"(r.ecx), "+d"(r.edx));
}

static uint32_t vmware_send(uint16_t cmd, uint32_t arg, uint32_t* out_ebx = nullptr,
                            uint32_t* out_ecx = nullptr, uint32_t* out_edx = nullptr) {
    VMwareBdoorRegs r;
    r.eax = VMWARE_BDOOR_MAGIC;
    r.ebx = arg;
    r.ecx = cmd;
    r.edx = VMWARE_BDOOR_PORT;
    vmware_bdoor(r);
    if (out_ebx) *out_ebx = r.ebx;
    if (out_ecx) *out_ecx = r.ecx;
    if (out_edx) *out_edx = r.edx;
    return r.eax;
}

static void cpuid_query(uint32_t leaf, uint32_t subleaf,
                        uint32_t& eax, uint32_t& ebx,
                        uint32_t& ecx, uint32_t& edx) {
    asm volatile("cpuid"
                 : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                 : "a"(leaf), "c"(subleaf));
}

static bool starts_with(const char* value, const char* prefix) {
    while (*prefix) {
        if (*value++ != *prefix++) {
            return false;
        }
    }
    return true;
}

static bool is_valid_relative_packet_start(uint8_t value) {
    return (value & PS2_PACKET_START_BIT) != 0;
}

static uint8_t recover_relative_packet_sync(uint8_t* packet, uint8_t packet_bytes) {
    for (uint8_t start = 1; start < packet_bytes; start++) {
        if (!is_valid_relative_packet_start(packet[start])) {
            continue;
        }

        uint8_t carry = (uint8_t)(packet_bytes - start);
        for (uint8_t index = 0; index < carry; index++) {
            packet[index] = packet[start + index];
        }
        return carry;
    }

    return 0;
}

static HypervisorKind detect_hypervisor_kind() {
    uint32_t eax = 0;
    uint32_t ebx = 0;
    uint32_t ecx = 0;
    uint32_t edx = 0;
    cpuid_query(1, 0, eax, ebx, ecx, edx);
    if ((ecx & CPUID_HYPERVISOR_BIT) == 0) {
        return HYP_NONE;
    }

    cpuid_query(0x40000000, 0, eax, ebx, ecx, edx);
    char vendor[13];
    ((uint32_t*)&vendor[0])[0] = ebx;
    ((uint32_t*)&vendor[4])[0] = ecx;
    ((uint32_t*)&vendor[8])[0] = edx;
    vendor[12] = 0;

    if (starts_with(vendor, "VBoxVBoxVBox")) return HYP_VBOX;
    if (starts_with(vendor, "VMwareVMware")) return HYP_VMWARE;
    if (starts_with(vendor, "KVMKVMKVM")) return HYP_VMWARE;
    // Hyper-V / Xen fall through to none for our purposes.
    return HYP_NONE;
}

[[maybe_unused]] static bool is_virtualbox_hypervisor() {
    return detect_hypervisor_kind() == HYP_VBOX;
}

static void vbox_init_request(VBoxVMMDevRequestHeader* header, uint32_t request_type, uint32_t size) {
    header->size = size;
    header->version = VBOX_VMMDEV_REQUEST_VERSION;
    header->request_type = request_type;
    header->rc = -1;
    header->reserved1 = 0;
    header->requestor = 0;
}

static bool vbox_submit_request(VBoxVMMDevRequestHeader* header) {
    if (!vbox_vmmdev_port) {
        return false;
    }

    uintptr_t phys_addr = (uintptr_t)KernelPhysOf(header);   // kernel image / direct-map pointer -> device address
    if ((phys_addr >> 32) != 0) {
        SerialLogger::Log("Mouse: VBox request buffer above 4GiB, skipping VMMDev\r\n");
        return false;
    }

    asm volatile("" ::: "memory");
    outl((uint16_t)(vbox_vmmdev_port + VBOX_VMMDEV_PORT_OFF_REQUEST), (uint32_t)phys_addr);
    asm volatile("" ::: "memory");
    return header->rc >= 0;
}

static uint16_t vbox_find_request_port() {
    for (uint16_t bus = 0; bus < 256; bus++) {
        for (uint8_t dev = 0; dev < 32; dev++) {
            for (uint8_t func = 0; func < 8; func++) {
                uint16_t vbx_ven = PCI::GetVendor((uint8_t)bus, dev, func);
                if (vbx_ven == 0xFFFF && func == 0) break;   // empty slot: skip 7 functions
                if (vbx_ven != VBOX_PCI_VENDOR_ID) {
                    continue;
                }
                if (PCI::GetDevice((uint8_t)bus, dev, func) != VBOX_VMMDEV_DEVICE_ID) {
                    continue;
                }

                for (int bar = 0; bar < 6; bar++) {
                    uint32_t bar_value = PCI::GetBAR((uint8_t)bus, dev, func, bar);
                    if ((bar_value & 0x1u) == 0) {
                        continue;
                    }
                    return (uint16_t)(bar_value & ~0x3u);
                }
            }
        }
    }

    return 0;
}

static int vbox_scale_pointer_axis(int value, int max_pixels) {
    if (value < 0) {
        value = 0;
    } else if (value > VBOX_VMMDEV_MOUSE_RANGE_MAX) {
        value = VBOX_VMMDEV_MOUSE_RANGE_MAX;
    }

    if (max_pixels <= 1) {
        return 0;
    }

    return (int)(((uint64_t)(uint32_t)value * (uint64_t)(max_pixels - 1)) / (uint64_t)VBOX_VMMDEV_MOUSE_RANGE_MAX);
}
}

static bool g_no_ps2 = false;   // kurono.ps2mouse=0: as if nothing answered on the aux port
void Mouse::SetNoPs2(bool on) { g_no_ps2 = on; }

struct MouseUserCfg {
    uint16_t speed_mul, accel_mul, sensitivity_mul;
    uint8_t palm_threshold, deadzone_px;
    uint8_t map_left, map_right, map_middle, map_x1, map_x2;
    bool invert_scroll, natural_scroll, tap_to_click, two_finger_scroll, edge_scroll;
    bool cursor_visible, auto_draw;
};
static MouseUserCfg g_user_cfg;
static bool g_user_cfg_ok = false;
bool Mouse::DevSelfTest() {
    bool ok = true;

    // a usb absolute pointer's wheel must be delivered even when no ps2
    // stream is enabled.
    int32_t s_dx = pending_motion_dx, s_dy = pending_motion_dy, s_dz = pending_wheel_dz;
    bool s_dirty = pending_motion_dirty;
    uint16_t s_h = ev_head, s_t = ev_tail;
    bool s_ps2 = ps2_poll_enabled, s_vbox = vbox_vmmdev_available, s_vmw = vmware_available;
    ps2_poll_enabled = false;
    vbox_vmmdev_available = false;
    vmware_available = false;
    pending_motion_dx = pending_motion_dy = 0;
    pending_motion_dirty = false;
    pending_wheel_dz = 2;
    ev_head = ev_tail = 0;
    Poll();
    bool flushed = false;
    if (HasEvent()) {
        Event e = GetEvent();
        flushed = (e.type == 3 && e.dz == 2);
    }
    pending_motion_dx = s_dx; pending_motion_dy = s_dy; pending_wheel_dz = s_dz;
    pending_motion_dirty = s_dirty;
    ev_head = s_h; ev_tail = s_t;
    ps2_poll_enabled = s_ps2; vbox_vmmdev_available = s_vbox; vmware_available = s_vmw;
    if (!flushed) ok = false;
    SerialLogger::Log(flushed ? "[devself] mouse flush usb absolute without ps2: ok\r\n"
                              : "[devself] mouse flush usb absolute without ps2: FAIL\r\n");

    // the pointer tuning and position must survive a resume input re-init.
    uint16_t s_speed = speed_mul, s_accel = accel_mul, s_sens = sensitivity_mul;
    uint8_t s_palm = palm_threshold, s_dead = deadzone_px;
    uint8_t s_ml = map_left, s_mr = map_right, s_mm = map_middle, s_mx1 = map_x1, s_mx2 = map_x2;
    bool s_inv = invert_scroll, s_nat = natural_scroll, s_tap = tap_to_click;
    bool s_two = two_finger_scroll, s_edge = edge_scroll, s_vis = cursor_visible, s_auto = auto_draw;
    int s_mx = mx, s_my = my;

    SetSpeed(7); SetAcceleration(3); SetSensitivity(5);
    SetPalmRejection(42); SetDeadzone(9);
    SetButtonMap(2, 4, 1, 8, 16);
    SetInvertScroll(true); SetNaturalScroll(true);
    SetTapToClick(true); SetTwoFingerScroll(true); SetEdgeScroll(true);
    cursor_visible = false; auto_draw = false;
    mx = 123; my = 45;
    SnapshotUserConfig();
    Suspend::ReinitInputForResume();
    bool cfg = speed_mul == 7 && accel_mul == 3 && sensitivity_mul == 5 &&
               palm_threshold == 42 && deadzone_px == 9 &&
               map_left == 2 && map_right == 4 && map_middle == 1 &&
               map_x1 == 8 && map_x2 == 16 &&
               invert_scroll && natural_scroll && tap_to_click &&
               two_finger_scroll && edge_scroll &&
               !cursor_visible && !auto_draw && mx == 123 && my == 45;
    if (!cfg) ok = false;
    SerialLogger::Log(cfg ? "[devself] mouse config across resume reinit: ok\r\n"
                          : "[devself] mouse config across resume reinit: FAIL\r\n");

    speed_mul = s_speed; accel_mul = s_accel; sensitivity_mul = s_sens;
    palm_threshold = s_palm; deadzone_px = s_dead;
    map_left = s_ml; map_right = s_mr; map_middle = s_mm; map_x1 = s_mx1; map_x2 = s_mx2;
    invert_scroll = s_inv; natural_scroll = s_nat; tap_to_click = s_tap;
    two_finger_scroll = s_two; edge_scroll = s_edge; cursor_visible = s_vis; auto_draw = s_auto;
    mx = s_mx; my = s_my;
    return ok;
}

void Mouse::SnapshotUserConfig() {
    g_user_cfg.speed_mul = speed_mul; g_user_cfg.accel_mul = accel_mul;
    g_user_cfg.sensitivity_mul = sensitivity_mul;
    g_user_cfg.palm_threshold = palm_threshold; g_user_cfg.deadzone_px = deadzone_px;
    g_user_cfg.map_left = map_left; g_user_cfg.map_right = map_right;
    g_user_cfg.map_middle = map_middle; g_user_cfg.map_x1 = map_x1; g_user_cfg.map_x2 = map_x2;
    g_user_cfg.invert_scroll = invert_scroll; g_user_cfg.natural_scroll = natural_scroll;
    g_user_cfg.tap_to_click = tap_to_click; g_user_cfg.two_finger_scroll = two_finger_scroll;
    g_user_cfg.edge_scroll = edge_scroll;
    g_user_cfg.cursor_visible = cursor_visible; g_user_cfg.auto_draw = auto_draw;
    g_user_cfg_ok = true;
}
void Mouse::RestoreUserConfig() {
    if (!g_user_cfg_ok) return;
    speed_mul = g_user_cfg.speed_mul; accel_mul = g_user_cfg.accel_mul;
    sensitivity_mul = g_user_cfg.sensitivity_mul;
    palm_threshold = g_user_cfg.palm_threshold; deadzone_px = g_user_cfg.deadzone_px;
    map_left = g_user_cfg.map_left; map_right = g_user_cfg.map_right;
    map_middle = g_user_cfg.map_middle; map_x1 = g_user_cfg.map_x1; map_x2 = g_user_cfg.map_x2;
    invert_scroll = g_user_cfg.invert_scroll; natural_scroll = g_user_cfg.natural_scroll;
    tap_to_click = g_user_cfg.tap_to_click; two_finger_scroll = g_user_cfg.two_finger_scroll;
    edge_scroll = g_user_cfg.edge_scroll;
    cursor_visible = g_user_cfg.cursor_visible; auto_draw = g_user_cfg.auto_draw;
}
void Mouse::Init() {
    mx = Graphics::GetWidth() / 2;
    my = Graphics::GetHeight() / 2;
    lastx = mx; lasty = my;
    
    SerialLogger::Log("Mouse: Initializing Enhanced Driver...\r\n");
    
    // reset performance stats
    perf_stats = {0};
    detected_hypervisor = detect_hypervisor_kind();
    virtualbox_compat_mode = (detected_hypervisor == HYP_VBOX);
    ps2_poll_enabled = false;
    has_scroll = false;
    has_xbuttons = false;
    packet_len = 3;

    FlushOutput();

    // Linux's i8042 path flushes stale controller bytes before probing AUX,
    // toggles the port, and verifies the controller config. Do the same here
    // so BAT/ID bytes from power-on do not get mistaken for failed ACKs.
    WriteCmd(0xA8);
    uint8_t ccb = 0;
    bool have_ccb = ReadControllerConfig(ccb);
    if (have_ccb) {
        ccb &= (uint8_t)~0x20; // AUX clock enabled
        ccb &= (uint8_t)~0x02; // keep IRQ delivery off, we poll
        // never let this read-modify-write hurt the keyboard side: force
        // the keyboard bits back to what Keyboard::Init programmed (clock
        // on, irq on for hlt wake, set-1 translation) in case the ccb we
        // read was stale/garbage.
        ccb &= (uint8_t)~0x10; // keyboard clock stays enabled
        ccb |= 0x01;           // keyboard irq stays on
        ccb |= 0x40;           // set-1 translation stays on
        if (!WriteControllerConfig(ccb)) {
            SerialLogger::Log("Mouse: Failed to write controller config\r\n");
        }
        // belt-and-suspenders: explicitly re-enable the keyboard interface
        // (0xae) -- harmless if already enabled.
        WriteCmd(0xAE);
    } else {
        SerialLogger::Log("Mouse: Failed to read controller config\r\n");
    }
    FlushOutput();

    uint8_t reset_id = 0;
    bool reset_ok = !g_no_ps2 && ResetDevice(reset_id);
    if (reset_ok) {
        SerialLogger::Log("Mouse: Reset/BAT OK id=");
        SerialLogger::LogHex(reset_id);
        SerialLogger::Log("\r\n");
    } else {
        SerialLogger::Log("Mouse: Reset/BAT did not complete cleanly\r\n");
    }

    // defaults
    bool defaults_ok = !g_no_ps2 && SendMouseByteAwaitAck(PS2_CMD_SET_DEFAULTS, 100000, 2);
    if (defaults_ok) {
        SerialLogger::Log("Mouse: Defaults Set (ACK)\r\n");
    } else {
        SerialLogger::Log("Mouse: Defaults Failed (No ACK) - Ignoring\r\n");
    }
    
    FlushOutput();

    // intellimouse handshake: a ps/2 mouse reports id 0x00 until the host asks
    // for wheel mode with the magic sample-rate sequence 200,100,80. only then
    // does the id read back 0x03 and the 4th (z/wheel) packet byte flow.
    {
        static const uint8_t magic[3] = { 200, 100, 80 };
        bool seq_ok = !g_no_ps2;
        for (int i = 0; i < 3 && seq_ok; i++) {
            seq_ok = SendMouseByteAwaitAck(PS2_CMD_SET_SAMPLE_RATE, 100000, 2) &&
                     SendMouseByteAwaitAck(magic[i], 100000, 2);
        }
        if (!seq_ok)
            SerialLogger::Log("Mouse: IntelliMouse handshake not acked\r\n");
        FlushOutput();
    }

    uint8_t detected_id = ReadID();
    if (detected_id == PS2_ID_STANDARD) {
        detected_id = reset_id;
    }
    if (detected_id == PS2_ID_INTELLIMOUSE) {
        has_scroll = true;
        packet_len = 4;
        SerialLogger::Log("Mouse: IntelliMouse detected (scroll wheel)\r\n");
    } else if (detected_id == PS2_ID_EXPLORER) {
        has_scroll = true;
        has_xbuttons = true;
        packet_len = 4;
        SerialLogger::Log("Mouse: IntelliMouse Explorer detected (5-button)\r\n");
    } else {
        has_scroll = false;
        has_xbuttons = false;
        packet_len = 3;
        SerialLogger::Log("Mouse: Standard PS/2 mouse\r\n");
    }

    // enable streaming
    bool streaming_ok = !g_no_ps2 && SendMouseByteAwaitAck(PS2_CMD_ENABLE_STREAM, 100000, 3);
    if (streaming_ok) {
        SerialLogger::Log("Mouse: Streaming Enabled (ACK)\r\n");
    } else {
        SerialLogger::Log("Mouse: Streaming Failed (No ACK) - Ignoring\r\n");
    }
    if (!reset_ok && !defaults_ok && !streaming_ok) {
        // nothing on the aux port (a laptop with an i2c touchpad): the bytes meant for it may
        // have gone to the keyboard. close the port as the firmware had it and start the
        // keyboard once more.
        WriteCmd(0xA7);
        uint8_t c2 = 0;
        if (ReadControllerConfig(c2)) {
            c2 = (uint8_t)((c2 | 0x61) & ~0x12);   // aux off, keyboard clock on, set 1, irq 1
            WriteControllerConfig(c2);
        }
        WriteCmd(0xAE);
        Keyboard::Restart();
        SerialLogger::Log("Mouse: no ps/2 mouse here, aux port closed, keyboard started again\r\n");
    }
    
    // initialize enhanced settings
    pkt_i = 0;
    speed_mul = 1;
    invert_scroll = false;
    cursor_visible = true;
    left_down = false;
    DropClicks();
    right_clicked = false;
    buttons = 0;
    prev_buttons = 0;
    tap_to_click = false;
    two_finger_scroll = true;
    edge_scroll = false;
    palm_threshold = 5;
    accel_mul = 1;
    deadzone_px = 0;
    sensitivity_mul = 1;
    natural_scroll = false;
    map_left = 0x01; map_right = 0x02; map_middle = 0x04; map_x1 = 0x10; map_x2 = 0x20;
    if (!has_scroll && !has_xbuttons) packet_len = 3;
    device_type = DevMouse;
    abs_mode = false;
    abs_proto = 0;
    device_capabilities = 0x01;
    abs_maxx = 0; abs_maxy = 0; scroll_rest = 0;

    InitVirtualBoxIntegration();
    InitVMwareIntegration();

    ps2_poll_enabled = streaming_ok;
    bool absolute_fallback_ok = vbox_vmmdev_available || vmware_available;
    if (!ps2_poll_enabled && !absolute_fallback_ok) {
        cursor_visible = false;
        auto_draw = false;
        device_type = DevUnknown;
        FlushOutput();
        SerialLogger::Log("Mouse: Disabled - no acknowledged PS/2 stream or host integration\r\n");
        return;
    }

    if (!ps2_poll_enabled) {
        SerialLogger::Log("Mouse: PS/2 stream unavailable, waiting for host absolute input\r\n");
    }

    smooth_inited = false;
    subpixel_x_q8 = 0;
    subpixel_y_q8 = 0;
    pending_motion_dx = 0;
    pending_motion_dy = 0;
    pending_wheel_dz = 0;
    pending_motion_dirty = false;
    ev_head = 0;
    ev_tail = 0;

    DrawAt(mx, my);
    if (detected_hypervisor == HYP_VBOX) {
        SerialLogger::Log("Mouse: VirtualBox compatibility mode enabled\r\n");
    } else if (detected_hypervisor == HYP_VMWARE) {
        SerialLogger::Log("Mouse: VMware compatibility mode enabled\r\n");
    }
    if (ps2_poll_enabled) {
        SerialLogger::Log("Mouse: Compatibility PS/2 mode enabled\r\n");
    }
    SerialLogger::Log("Mouse: Enhanced Driver initialized\r\n");
}

void Mouse::InitVirtualBoxIntegration() {
    vbox_vmmdev_available = false;
    vbox_absolute_mode = false;
    vbox_vmmdev_port = 0;
    vbox_mouse_features = 0;
    vbox_guest_info_reported = false;
    vbox_waiting_for_live_absolute_sample = true;

    if (detected_hypervisor != HYP_VBOX) {
        return;
    }

    vbox_vmmdev_port = vbox_find_request_port();
    if (!vbox_vmmdev_port) {
        SerialLogger::Log("Mouse: VBox VMMDev request port not found\r\n");
        return;
    }

    SerialLogger::Log("Mouse: VBox VMMDev request port 0x");
    SerialLogger::LogHex(vbox_vmmdev_port);
    SerialLogger::Log("\r\n");

    // reportguestinfo must come first. it sets fu32AdditionsOk, and the host only honors
    // SetMouseStatus after that. without it, almost every other VMMDev request returns
    // VERR_VERSION_MISMATCH.
    vbox_init_request(&vbox_report_guest_info_request.header,
                      VBOX_VMMDEV_REQ_REPORT_GUEST_INFO,
                      (uint32_t)sizeof(vbox_report_guest_info_request));
    vbox_report_guest_info_request.interface_version = VBOX_VMMDEV_GUEST_INTERFACE_VERSION;
    vbox_report_guest_info_request.os_type = VBOX_VMMDEV_GUEST_OS_TYPE_UNKNOWN;
    if (!vbox_submit_request(&vbox_report_guest_info_request.header)) {
        SerialLogger::Log("Mouse: VBox ReportGuestInfo failed rc=");
        SerialLogger::LogHex((uint32_t)vbox_report_guest_info_request.header.rc);
        SerialLogger::Log("\r\n");
        vbox_vmmdev_port = 0;
        return;
    }
    vbox_guest_info_reported = true;
    SerialLogger::Log("Mouse: VBox ReportGuestInfo OK (Additions handshake complete)\r\n");

    // Step 2 (best-effort): ReportGuestInfo2 with KuronoOS identity.
    vbox_init_request(&vbox_report_guest_info2_request.header,
                      VBOX_VMMDEV_REQ_REPORT_GUEST_INFO2,
                      (uint32_t)sizeof(vbox_report_guest_info2_request));
    vbox_report_guest_info2_request.additions_major = 7;
    vbox_report_guest_info2_request.additions_minor = 0;
    vbox_report_guest_info2_request.additions_build = 0;
    vbox_report_guest_info2_request.additions_revision = 0;
    vbox_report_guest_info2_request.additions_features = 0;
    const char* nm = "KuronoOS Guest Mouse Integration";
    for (int i = 0; i < 128; i++) vbox_report_guest_info2_request.name[i] = 0;
    for (int i = 0; nm[i] && i < 127; i++) vbox_report_guest_info2_request.name[i] = nm[i];
    (void)vbox_submit_request(&vbox_report_guest_info2_request.header);

    // Step 3 (best-effort): clear guest capabilities.
    vbox_init_request(&vbox_report_guest_caps_request.header,
                      VBOX_VMMDEV_REQ_REPORT_GUEST_CAPS,
                      (uint32_t)sizeof(vbox_report_guest_caps_request));
    vbox_report_guest_caps_request.caps = 0;
    (void)vbox_submit_request(&vbox_report_guest_caps_request.header);

    // setmousestatus advertises an absolute-input guest driver, with CAN_ABSOLUTE |
    // NEW_PROTOCOL as linux's vboxguest does. the guest draws its own cursor, so it does not
    // set GUEST_NEEDS_HOST_CURSOR.
    vbox_init_request(&vbox_set_mouse_status_request.header,
                      VBOX_VMMDEV_REQ_SET_MOUSE_STATUS,
                      (uint32_t)sizeof(vbox_set_mouse_status_request));
    vbox_set_mouse_status_request.mouse_features =
        VBOX_VMMDEV_MOUSE_GUEST_CAN_ABSOLUTE | VBOX_VMMDEV_MOUSE_NEW_PROTOCOL;
    vbox_set_mouse_status_request.pointer_x = 0;
    vbox_set_mouse_status_request.pointer_y = 0;

    if (!vbox_submit_request(&vbox_set_mouse_status_request.header)) {
        SerialLogger::Log("Mouse: VBox SetMouseStatus failed rc=");
        SerialLogger::LogHex((uint32_t)vbox_set_mouse_status_request.header.rc);
        SerialLogger::Log("\r\n");
        vbox_vmmdev_port = 0;
        return;
    }

    vbox_vmmdev_available = true;
    vbox_mouse_features = vbox_set_mouse_status_request.mouse_features;
    SerialLogger::Log("Mouse: VBox absolute pointer integration ENABLED (mouse_features=");
    SerialLogger::LogHex(vbox_mouse_features);
    SerialLogger::Log(")\r\n");
}

void Mouse::InitVMwareIntegration() {
    vmware_available = false;
    vmware_absolute_mode = false;
    vmware_version = 0;
    vmware_last_raw_x = 0xFFFFFFFFu;
    vmware_last_raw_y = 0xFFFFFFFFu;
    vmware_last_raw_buttons = 0xFFFFFFFFu;

    if (detected_hypervisor != HYP_VMWARE) {
        return;
    }

    // Linux vmmouse first probes GETVERSION, then does ENABLE -> STATUS ->
    // DATA(version id) -> RESTRICT -> REQUEST_ABSOLUTE.
    uint32_t response = ~VMWARE_BDOOR_MAGIC;
    uint32_t hypervisor_type = 0;
    uint32_t version = vmware_send(VMWARE_CMD_GETVERSION, 0, &response, &hypervisor_type, nullptr);
    if (response != VMWARE_BDOOR_MAGIC || version == 0xFFFFFFFFu) {
        SerialLogger::Log("Mouse: VMware backdoor probe failed\r\n");
        return;
    }
    vmware_version = version;
    SerialLogger::Log("Mouse: VMware backdoor present, version=");
    SerialLogger::LogHex(vmware_version);
    SerialLogger::Log("\r\n");

    vmware_send(VMWARE_CMD_ABSPOINTER_COMMAND, VMWARE_VMMOUSE_CMD_ENABLE);
    uint32_t status = vmware_send(VMWARE_CMD_ABSPOINTER_STATUS, 0);
    if ((status & VMWARE_ABSPOINTER_STATUS_ERROR) == VMWARE_ABSPOINTER_STATUS_ERROR ||
        (status & 0x0000FFFFu) == 0) {
        SerialLogger::Log("Mouse: VMware vmmouse enable failed\r\n");
        vmware_send(VMWARE_CMD_ABSPOINTER_COMMAND, VMWARE_VMMOUSE_CMD_DISABLE);
        return;
    }

    uint32_t vmmouse_version = vmware_send(VMWARE_CMD_ABSPOINTER_DATA, 1);
    if (vmmouse_version != VMWARE_VERSION_ID) {
        SerialLogger::Log("Mouse: VMware vmmouse version mismatch value=");
        SerialLogger::LogHex(vmmouse_version);
        SerialLogger::Log("\r\n");
        vmware_send(VMWARE_CMD_ABSPOINTER_COMMAND, VMWARE_VMMOUSE_CMD_DISABLE);
        return;
    }

    vmware_send(VMWARE_CMD_ABSPOINTER_RESTRICT, VMWARE_RESTRICT_CPL0);
    vmware_send(VMWARE_CMD_ABSPOINTER_COMMAND, VMWARE_VMMOUSE_CMD_REQUEST_ABSOLUTE);

    vmware_available = true;
    SerialLogger::Log("Mouse: VMware vmmouse absolute integration ENABLED\r\n");
}

// the last two motion reports with their times, for the drawn position. written
// by whichever poller pushes, read by the gui; a torn read fails the path's own
// check against mx, my and draws the true position.
static PointerSmooth::Path g_path;
static bool g_smooth = true;   // kurono.pointer.smooth
void Mouse::SetSmooth(bool on) { g_smooth = on; }
bool Mouse::DrawPos(uint64_t now_ns, uint64_t frame_ns, int* x, int* y) {
    *x = mx;
    *y = my;
    if (!g_smooth) return false;
    const PointerSmooth::Path p = g_path;
    return p.At(now_ns, frame_ns, *x, *y, x, y);
}

namespace {
struct Press { int x, y; uint32_t ms; };
Press g_press[8];
uint8_t g_press_head, g_press_tail;      // one producer (the drivers), one consumer (whoever draws)
int g_click_x, g_click_y;
uint32_t g_press_ms;
const uint32_t PRESS_STALE_MS = 2000;    // nobody took it for this long: not a click any more
}

// SPSC ring push. Drops on overflow rather than corrupting the reader.
void Mouse::RingPush(const Mouse::Event& e) {
    HwInfo::NoteMouseEvent();   // bare-metal input diagnostics
    if (e.type == 0 && g_smooth) g_path.Report(FramePacer::NowNs(), e.x, e.y);
    uint16_t h = __atomic_load_n(&ev_head, __ATOMIC_RELAXED);
    uint16_t t = __atomic_load_n(&ev_tail, __ATOMIC_ACQUIRE);
    uint16_t next = (uint16_t)((h + 1) & 255);
    if (next == (t & 255)) return;
    events[h & 255] = e;
    events[h & 255].ms = (uint32_t)Timer::GetRealMs();
    __atomic_store_n(&ev_head, next, __ATOMIC_RELEASE);
    KernelProcesses::InputPoke();   // wake the gui and input processes
}

static int32_t g_finger = 0;
static uint8_t g_finger_end = 0;
void Mouse::FingerScroll(int v120, bool ended) {
    if (invert_scroll) v120 = -v120;
    if (v120) __atomic_add_fetch(&g_finger, v120, __ATOMIC_ACQ_REL);
    if (ended) __atomic_store_n(&g_finger_end, 1, __ATOMIC_RELEASE);
    KernelProcesses::InputPoke();
}
static int32_t g_finger_h = 0;                 // sideways, + right
static int32_t g_fling_h = 0, g_fling_v = 0;   // speed at the lift
static uint8_t g_pad_touch = 0, g_pump = 0, g_real_mouse = 0;
static uint8_t g_pad_buttons = 0;
bool Mouse::HasFinger() { return __atomic_load_n(&g_finger, __ATOMIC_ACQUIRE) != 0 || __atomic_load_n(&g_finger_h, __ATOMIC_ACQUIRE) != 0 || __atomic_load_n(&g_finger_end, __ATOMIC_ACQUIRE) || __atomic_load_n(&g_pump, __ATOMIC_ACQUIRE); }
void Mouse::PokePump() {
    __atomic_store_n(&g_pump, 1, __ATOMIC_RELEASE);
    KernelProcesses::InputPoke();
}
void Mouse::PadScroll(int h, int v) {
    if (v) __atomic_add_fetch(&g_finger, -v, __ATOMIC_ACQ_REL);   // the wheel counts up as +
    if (h) __atomic_add_fetch(&g_finger_h, h, __ATOMIC_ACQ_REL);
    KernelProcesses::InputPoke();
}
void Mouse::PadScrollEnd(int vh, int vv) {
    __atomic_store_n(&g_fling_h, vh, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fling_v, vv, __ATOMIC_RELEASE);
    // the finger that scrolled came down before this, only a later one stops the page
    __atomic_store_n(&g_pad_touch, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_finger_end, 1, __ATOMIC_RELEASE);
    KernelProcesses::InputPoke();
}
void Mouse::TakePadScrollSpeed(int* vh, int* vv) {
    *vh = __atomic_exchange_n(&g_fling_h, 0, __ATOMIC_ACQ_REL);
    *vv = __atomic_exchange_n(&g_fling_v, 0, __ATOMIC_ACQ_REL);
}
void Mouse::KeepPump() { __atomic_store_n(&g_pump, 1, __ATOMIC_RELEASE); }
int Mouse::TakeFingerH() { __atomic_store_n(&g_pump, 0, __ATOMIC_RELEASE); return __atomic_exchange_n(&g_finger_h, 0, __ATOMIC_ACQ_REL); }
void Mouse::PadTouch() { __atomic_store_n(&g_pad_touch, 1, __ATOMIC_RELEASE); }
bool Mouse::TakePadTouch() { return __atomic_exchange_n(&g_pad_touch, 0, __ATOMIC_ACQ_REL) != 0; }
bool Mouse::RealMouseSeen() { return __atomic_load_n(&g_real_mouse, __ATOMIC_ACQUIRE) != 0; }
void Mouse::ForgetRealMouse() { __atomic_store_n(&g_real_mouse, 0, __ATOMIC_RELEASE); }
int Mouse::TakeFinger(bool* ended) {
    // the end mark first: a distance that comes after it is the next touch's
    bool e = __atomic_exchange_n(&g_finger_end, 0, __ATOMIC_ACQ_REL) != 0;
    if (ended) *ended = e;
    return __atomic_exchange_n(&g_finger, 0, __ATOMIC_ACQ_REL);
}
void Mouse::PushWheel(int notches) {
    if (!notches) return;
    Event e{};
    e.type = 3; e.x = mx; e.y = my; e.dz = notches; e.buttons = buttons; e.time_us = TimeManager::NowUTC().us;
    RingPush(e);
}

// usb tablet / absolute pointer report = [buttons, Xlo, Xhi, Ylo, Yhi, (wheel)].
// qemu's usb-tablet reports X/Y over the hid logical range 0..0x7FFF; map to the
// live screen and feed the shared absolute path (the one vmmouse also uses), so
// the tablet places the cursor at an absolute position instead of being
// mis-decoded as a 3-byte relative boot mouse.
void Mouse::ProcessUSBAbsReport(const uint8_t* report, int len) {
    HwInfo::NoteUsbMouse();   // absolute tablet reports count as usb mouse input
    if (!report || len < 5) return;
    uint8_t hw = 0;
    if (report[0] & 0x01) hw |= 0x01;   // left
    if (report[0] & 0x02) hw |= 0x02;   // right
    if (report[0] & 0x04) hw |= 0x04;   // middle
    int ax = (int)report[1] | ((int)report[2] << 8);
    int ay = (int)report[3] | ((int)report[4] << 8);
    int wheel = (len >= 6) ? (int)(int8_t)report[5] : 0;
    const int LOGMAX = 0x7FFF;
    int w = Graphics::GetWidth(); int h = Graphics::GetHeight();
    if (w < 1) w = 1; if (h < 1) h = 1;
    int sx = (int)((long long)ax * (w - 1) / LOGMAX);
    int sy = (int)((long long)ay * (h - 1) / LOGMAX);
    EmitHostAbsoluteSample(sx, sy, hw, wheel);
}

void Mouse::EmitHostAbsoluteSample(int new_x, int new_y, uint8_t hw_buttons, int wheel_delta) {
    perf_stats.packets_processed++;
    Mouse::Show();   // any host pointer sample means the cursor is live

    int w = Graphics::GetWidth();
    int h = Graphics::GetHeight();
    if (w <= 0) w = 1;
    if (h <= 0) h = 1;
    if (new_x < 0) new_x = 0; else if (new_x >= w) new_x = w - 1;
    if (new_y < 0) new_y = 0; else if (new_y >= h) new_y = h - 1;
    Outputs::Constrain(&new_x, &new_y);   // stay inside a live output

    int old_x = mx;
    int old_y = my;
    int rel_dx = new_x - old_x;
    int rel_dy = old_y - new_y;

    uint8_t new_buttons = MapButtons(hw_buttons);
    bool left = (new_buttons & 0x01) != 0;
    bool right = (new_buttons & 0x02) != 0;
    if (left && !(prev_buttons & 0x01)) {
        NotePress(new_x, new_y);
        SerialLogger::Log("Mouse: Left Click\r\n");
    }
    if (right && !(prev_buttons & 0x02)) {
        right_clicked = true;
        SerialLogger::Log("Mouse: Right Click\r\n");
    }
    left_down = left;
    buttons = new_buttons;

    if (rel_dx || rel_dy) {
        Mouse::Show();   // a live pointer implies a visible cursor (usb-only laptops)
        UiDiag::NoteMotion();
        lastx = old_x;
        lasty = old_y;
        mx = new_x;
        my = new_y;
        // move the hardware cursor from the input path, not the compositor:
        // an idle damage-gated gui loop can sleep 16 ms, and the pointer must
        // not inherit that cadence (kurono.igpu.accel=1).
        if (cursor_visible && IntelAccel::Enabled()) IntelAccel::CursorUpdate(mx, my);
        if (cursor_visible && auto_draw) {
            ClearAt(lastx, lasty);
            DrawAt(mx, my);
        }
        // Coalesce - multiple absolute samples per Poll() tick collapse into a
        // single motion event holding cumulative deltas + the final position.
        pending_motion_dx += rel_dx;
        pending_motion_dy += rel_dy;
        pending_motion_dirty = true;
    }

    if (wheel_delta) {
        if (invert_scroll) wheel_delta = -wheel_delta;
        pending_wheel_dz += wheel_delta;
    }

    uint8_t changed = (uint8_t)(new_buttons ^ prev_buttons);
    if (changed) {
        // Flush motion before button edges so consumers see "moved to (x,y)
        // then clicked" in the right order.
        if (pending_motion_dirty) {
            uint64_t ts = TimeManager::NowUTC().us;
            Event me{};
            me.type = 0; me.x = mx; me.y = my;
            me.dx = pending_motion_dx; me.dy = pending_motion_dy;
            me.buttons = new_buttons; me.time_us = ts;
            RingPush(me);
            pending_motion_dx = pending_motion_dy = 0;
            pending_motion_dirty = false;
        }
        uint64_t ts = TimeManager::NowUTC().us;
        for (int i = 0; i < 5; i++) {
            uint8_t mask = (i == 0 ? 0x01 : i == 1 ? 0x02 : i == 2 ? 0x04 : i == 3 ? 0x08 : 0x10);
            if (!(changed & mask)) continue;
            Event e{};
            e.type = (uint8_t)((new_buttons & mask) ? 1 : 2);
            e.x = mx; e.y = my; e.button = (uint8_t)i;
            e.buttons = new_buttons; e.time_us = ts;
            RingPush(e);
        }
    }
    prev_buttons = new_buttons;
}

// usb hid boot-protocol mouse report decode:
// byte0 buttons (bit 0 left, bit 1 right, bit 2 middle), byte1 dx,
// byte2 dy (+y down per HID), byte3 wheel (optional, +z up).
// they become the same events as ps/2, and a lock serializes kld injection against
// usb hid; the ps/2 interrupt takes no lock.
static Spinlock g_usb_report_lock;
static volatile bool g_inject_active;

// pixels from the touchpad engine: the same path as a usb report, without its scaling
void Mouse::PadMove(int dx, int dy) {
    const uint8_t rep[4] = { g_pad_buttons, 0, 0, 0 };
    const int px[2] = { dx, dy };
    g_inject_active = true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    ProcessUSBReport(rep, 4, true, px);
}
void Mouse::PadButtons(uint8_t mask) {
    g_pad_buttons = mask & 0x1f;
    PadMove(0, 0);
}

void Mouse::ProcessInjectedReport(const uint8_t* report, int len) {
    g_inject_active = true;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    ProcessUSBReport(report, len, true);
}

void Mouse::ProcessUSBReport(const uint8_t* report, int len) {
    ProcessUSBReport(report, len, false);
}

void Mouse::ProcessUSBReport(const uint8_t* report, int len, bool injected) {
    ProcessUSBReport(report, len, injected, nullptr);
}

void Mouse::ProcessUSBReport(const uint8_t* report, int len, bool injected, const int* pad_px) {
    uint64_t lock_flags = 0;
    bool locked = false;
    HwInfo::NoteUsbMouse();   // bare-metal input diagnostics
    if (!report || len < 3) return;

    perf_stats.packets_processed++;
    Mouse::Show();   // a usb hid mouse is a valid pointer even with no ps/2

    uint8_t hw_buttons = 0;
    if (report[0] & 0x01) hw_buttons |= 0x01; // left
    if (report[0] & 0x02) hw_buttons |= 0x02; // right
    if (report[0] & 0x04) hw_buttons |= 0x04; // middle
    if (report[0] & 0x08) hw_buttons |= 0x10; // button 4 -> x1 lane
    if (report[0] & 0x10) hw_buttons |= 0x20; // button 5 -> x2 lane

    int dx = (int)(int8_t)report[1];
    int dy_hid = (int)(int8_t)report[2];        // +down
    int wheel = (len >= 4) ? (int)(int8_t)report[3] : 0; // +up

    // apply the coarse user multipliers used by the PS/2 path so feel matches
    // (acceleration curve is intentionally left to the PS/2 stream; HID mice
    // are already reported at device dpi).
    int m_dx = dx * (int)speed_mul;
    int m_dy_down = dy_hid * (int)speed_mul;    // down-positive screen delta
    if (sensitivity_mul > 1) { m_dx *= (int)sensitivity_mul; m_dy_down *= (int)sensitivity_mul; }
    const bool pad = pad_px != nullptr;
    if (pad) { m_dx = pad_px[0]; m_dy_down = pad_px[1]; }
    else if (!injected && (dx || dy_hid)) __atomic_store_n(&g_real_mouse, 1, __ATOMIC_RELEASE);
    if (!pad && deadzone_px) {
        int dzp = (int)deadzone_px;
        if (m_dx > -dzp && m_dx < dzp) m_dx = 0;
        if (m_dy_down > -dzp && m_dy_down < dzp) m_dy_down = 0;
    }

    uint8_t new_buttons = MapButtons(hw_buttons);
    bool left = (new_buttons & 0x01) != 0;
    bool right = (new_buttons & 0x02) != 0;
    if (g_inject_active) { g_usb_report_lock.LockIrqSave(&lock_flags); locked = true; }
    // click lines as on main for a real mouse; an injected producer is
    // untrusted, so its lines are cut to one per 100 ms.
    bool log_clicks = true;
    if (injected) {
        static uint64_t last_ms;
        uint64_t nowc = Scheduler::NowMs();
        log_clicks = (nowc - last_ms >= 100);
        if (log_clicks) last_ms = nowc;
    }
    if (left && !left_down) { NotePress(mx, my); if (log_clicks) SerialLogger::Log("Mouse: Left Click\r\n"); }
    static bool usb_right_down = false;
    if (right && !usb_right_down) { right_clicked = true; if (log_clicks) SerialLogger::Log("Mouse: Right Click\r\n"); }
    usb_right_down = right;
    left_down = left;
    buttons = new_buttons;

    lastx = mx; lasty = my;
    int w = Graphics::GetWidth(); int h = Graphics::GetHeight();
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    int new_mx = mx + m_dx;
    int new_my = my + m_dy_down;              // down-positive
    if (new_mx < 0) new_mx = 0; else if (new_mx > w - 1) new_mx = w - 1;
    if (new_my < 0) new_my = 0; else if (new_my > h - 1) new_my = h - 1;
    Outputs::Constrain(&new_mx, &new_my);   // stay inside a live output
    int delivered_dx = new_mx - mx;
    int delivered_dy_up = my - new_my;         // event convention: + = up
    mx = new_mx; my = new_my;
    // the redraw runs outside the lock, with interrupts as before.
    if (locked) { g_usb_report_lock.UnlockIrqRestore(lock_flags); locked = false; }
    if (cursor_visible && IntelAccel::Enabled()) IntelAccel::CursorUpdate(mx, my);
    if (cursor_visible && auto_draw && (delivered_dx || delivered_dy_up)) {
        ClearAt(lastx, lasty);
        DrawAt(mx, my);
    }

    if (delivered_dx || delivered_dy_up) {
        Mouse::Show();
        UiDiag::NoteMotion();
    }
    uint64_t ts = TimeManager::NowUTC().us;
    if (g_inject_active) { g_usb_report_lock.LockIrqSave(&lock_flags); locked = true; }
    if (delivered_dx || delivered_dy_up) {
        Event e{};
        e.type = 0; e.x = mx; e.y = my;
        e.dx = delivered_dx; e.dy = delivered_dy_up;
        e.buttons = new_buttons; e.time_us = ts;
        RingPush(e);
        perf_stats.events_generated++;
    }

    uint8_t changed = (uint8_t)(new_buttons ^ prev_buttons);
    if (changed) {
        for (int i = 0; i < 5; i++) {
            uint8_t mask = (i == 0 ? 0x01 : i == 1 ? 0x02 : i == 2 ? 0x04 : i == 3 ? 0x08 : 0x10);
            if (!(changed & mask)) continue;
            Event e{};
            e.type = (uint8_t)((new_buttons & mask) ? 1 : 2);
            e.x = mx; e.y = my; e.button = (uint8_t)i;
            e.buttons = new_buttons; e.time_us = ts;
            RingPush(e);
        }
    }
    prev_buttons = new_buttons;

    if (wheel) {
        int dz = invert_scroll ? -wheel : wheel;
        Event e{};
        e.type = 3; e.x = mx; e.y = my; e.dz = dz;
        e.buttons = new_buttons; e.time_us = ts;
        RingPush(e);
    }
    if (locked) g_usb_report_lock.UnlockIrqRestore(lock_flags);
}

bool Mouse::PollVirtualBoxAbsolute() {
    if (!vbox_vmmdev_available) {
        return false;
    }

    vbox_init_request(&vbox_get_mouse_status_request.header,
                      VBOX_VMMDEV_REQ_GET_MOUSE_STATUS_EX,
                      (uint32_t)sizeof(vbox_get_mouse_status_request));
    vbox_get_mouse_status_request.mouse_features = 0;
    vbox_get_mouse_status_request.pointer_x = 0;
    vbox_get_mouse_status_request.pointer_y = 0;
    vbox_get_mouse_status_request.dz = 0;
    vbox_get_mouse_status_request.dw = 0;
    vbox_get_mouse_status_request.buttons = 0;

    if (!vbox_submit_request(&vbox_get_mouse_status_request.header)) {
        if (vbox_absolute_mode) {
            SerialLogger::Log("Mouse: VBox mouse polling failed, falling back to PS/2\r\n");
        }
        vbox_absolute_mode = false;
        smooth_inited = false;
        return false;
    }

    vbox_mouse_features = vbox_get_mouse_status_request.mouse_features;
    bool host_absolute = (vbox_mouse_features & (VBOX_VMMDEV_MOUSE_HOST_WANTS_ABSOLUTE | VBOX_VMMDEV_MOUSE_HOST_HAS_ABS_DEV)) != 0;
    if (host_absolute != vbox_absolute_mode) {
        vbox_absolute_mode = host_absolute;
        smooth_inited = false;
        // On any active<->inactive transition reset the raw tracker so the next
        // "real" sample isn't compared against a stale value (which would let a
        // 0,0 readback through as a valid movement).
        vbox_last_raw_x = 0xFFFFFFFFu;
        vbox_last_raw_y = 0xFFFFFFFFu;
        vbox_last_raw_buttons = 0xFFFFFFFFu;
        vbox_waiting_for_live_absolute_sample = host_absolute;
        SerialLogger::Log("Mouse: VBox absolute integration ");
        SerialLogger::Log(host_absolute ? "active" : "inactive");
        SerialLogger::Log("\r\n");
    }
    if (!host_absolute) {
        return false;
    }

    uint32_t raw_x = (uint32_t)vbox_get_mouse_status_request.pointer_x;
    uint32_t raw_y = (uint32_t)vbox_get_mouse_status_request.pointer_y;
    uint32_t raw_buttons = vbox_get_mouse_status_request.buttons;
    int wheel = vbox_get_mouse_status_request.dz;

    // Only emit when the host actually reports a change. This kills the
    // "snap to (0,0) on capture / first activation" warp: VBox returns the
    // last-known host pointer (often 0,0) until the user moves into the VM
    // window, and we'd rather sit still than warp.
    bool first_sample = (vbox_last_raw_x == 0xFFFFFFFFu);
    bool changed = (raw_x != vbox_last_raw_x) ||
                   (raw_y != vbox_last_raw_y) ||
                   (raw_buttons != vbox_last_raw_buttons) ||
                   (wheel != 0);
    vbox_last_raw_x = raw_x;
    vbox_last_raw_y = raw_y;
    vbox_last_raw_buttons = raw_buttons;
    if (first_sample || !changed) {
        // Swallow the very first reading and any "no-op" polls. Returning true
        // still claims the input path so PS/2 doesn't double-fire while
        // absolute integration is active.
        return true;
    }

    // vbox often reports 0,0 until the host pointer crosses into the vm window. those
    // coordinates are dropped until the first non-zero absolute sample arrives after
    // activation. after that, a real move to the top-left corner is accepted.
    if (vbox_waiting_for_live_absolute_sample) {
        if (raw_x == 0 && raw_y == 0) {
            return true;
        }
        vbox_waiting_for_live_absolute_sample = false;
    }

    int new_x = vbox_scale_pointer_axis((int32_t)raw_x, Graphics::GetWidth());
    int new_y = vbox_scale_pointer_axis((int32_t)raw_y, Graphics::GetHeight());

    uint8_t hw_buttons = 0;
    if (raw_buttons & VBOX_VMMDEV_MOUSE_BUTTON_LEFT)   hw_buttons |= 0x01;
    if (raw_buttons & VBOX_VMMDEV_MOUSE_BUTTON_RIGHT)  hw_buttons |= 0x02;
    if (raw_buttons & VBOX_VMMDEV_MOUSE_BUTTON_MIDDLE) hw_buttons |= 0x04;
    if (raw_buttons & VBOX_VMMDEV_MOUSE_BUTTON_X1)     hw_buttons |= 0x10;
    if (raw_buttons & VBOX_VMMDEV_MOUSE_BUTTON_X2)     hw_buttons |= 0x20;

    EmitHostAbsoluteSample(new_x, new_y, hw_buttons, wheel);
    return true;
}

bool Mouse::PollVMwareAbsolute() {
    if (!vmware_available) return false;

    bool delivered_any = false;
    // Linux drains the backdoor queue in 4-dword packets: status, x, y, z.
    for (int guard = 0; guard < 255; guard++) {
        uint32_t status = vmware_send(VMWARE_CMD_ABSPOINTER_STATUS, 0);
        if ((status & VMWARE_ABSPOINTER_STATUS_ERROR) == VMWARE_ABSPOINTER_STATUS_ERROR) {
            SerialLogger::Log("Mouse: VMware ABSPOINTER status error, disabling integration\r\n");
            vmware_send(VMWARE_CMD_ABSPOINTER_COMMAND, VMWARE_VMMOUSE_CMD_DISABLE);
            vmware_available = false;
            vmware_absolute_mode = false;
            vmware_last_raw_x = 0xFFFFFFFFu;
            vmware_last_raw_y = 0xFFFFFFFFu;
            vmware_last_raw_buttons = 0xFFFFFFFFu;
            return delivered_any;
        }
        uint32_t words = status & 0xFFFFu;
        if (words < 4) break;
        if ((words & 0x3u) != 0) {
            SerialLogger::Log("Mouse: VMware ABSPOINTER invalid queue length\r\n");
            vmware_send(VMWARE_CMD_ABSPOINTER_COMMAND, VMWARE_VMMOUSE_CMD_DISABLE);
            vmware_available = false;
            vmware_absolute_mode = false;
            return delivered_any;
        }

        uint32_t pkt_x = 0, pkt_y = 0, pkt_z = 0;
        uint32_t pkt_status = vmware_send(VMWARE_CMD_ABSPOINTER_DATA, 4, &pkt_x, &pkt_y, &pkt_z);

        uint8_t hw_buttons = 0;
        if (pkt_status & VMWARE_BTN_LEFT)   hw_buttons |= 0x01;
        if (pkt_status & VMWARE_BTN_RIGHT)  hw_buttons |= 0x02;
        if (pkt_status & VMWARE_BTN_MIDDLE) hw_buttons |= 0x04;

        // the wheel sign. a physical wheel down arrives positive, while a kurono wheel event
        // is positive for up, so it is negated as linux's vmmouse does.
        int wheel = -(int)(int8_t)(pkt_z & 0xFF);

        if (pkt_status & VMWARE_RELATIVE_PACKET) {
            int new_x = mx + (int32_t)pkt_x;
            int new_y = my - (int32_t)pkt_y;
            EmitHostAbsoluteSample(new_x, new_y, hw_buttons, wheel);
            delivered_any = true;
            continue;
        }

        if (!vmware_absolute_mode) {
            vmware_absolute_mode = true;
            smooth_inited = false;
            vmware_last_raw_x = 0xFFFFFFFFu;
            vmware_last_raw_y = 0xFFFFFFFFu;
            vmware_last_raw_buttons = 0xFFFFFFFFu;
            SerialLogger::Log("Mouse: VMware vmmouse absolute integration active\r\n");
        }

        // Same anti-warp gate as the VBox path: drop the first reading and any
        // packet whose raw coordinates+buttons match the previous one.
        bool first_sample = (vmware_last_raw_x == 0xFFFFFFFFu);
        bool changed = (pkt_x != vmware_last_raw_x) ||
                       (pkt_y != vmware_last_raw_y) ||
                       (pkt_status != vmware_last_raw_buttons) ||
                       (wheel != 0);
        vmware_last_raw_x = pkt_x;
        vmware_last_raw_y = pkt_y;
        vmware_last_raw_buttons = pkt_status;
        delivered_any = true;
        if (first_sample || !changed) {
            continue;
        }

        int sw = Graphics::GetWidth();
        int sh = Graphics::GetHeight();
        if (sw <= 1) sw = 2;
        if (sh <= 1) sh = 2;
        int new_x = (int)(((uint64_t)pkt_x * (uint64_t)(sw - 1)) / (uint64_t)VMWARE_RANGE_MAX);
        int new_y = (int)(((uint64_t)pkt_y * (uint64_t)(sh - 1)) / (uint64_t)VMWARE_RANGE_MAX);

        EmitHostAbsoluteSample(new_x, new_y, hw_buttons, wheel);
    }
    // Once vmmouse is enabled it should own the mouse stream; falling back to
    // raw PS/2 when the queue is momentarily empty causes duplicate/jittery
    // motion in VMware because both paths race to update the cursor.
    return vmware_available || delivered_any;
}

Mouse::DeviceType Mouse::DetectDeviceType() {
    // Mirror Linux's psmouse extension probe sequence.
    if (!CommandArg(PS2_CMD_SET_SAMPLE_RATE, 200)) return DevMouse;
    if (!CommandArg(PS2_CMD_SET_SAMPLE_RATE, 100)) return DevMouse;
    if (!CommandArg(PS2_CMD_SET_SAMPLE_RATE, 80)) return DevMouse;

    uint8_t device_id = ReadID();

    if (device_id == PS2_ID_INTELLIMOUSE) {
        has_scroll = true;
        packet_len = 4;
        SerialLogger::Log("Mouse: IntelliMouse detected (scroll wheel)\r\n");
        return DevMouse;
    }

    if (!CommandArg(PS2_CMD_SET_SAMPLE_RATE, 200)) return DevMouse;
    if (!CommandArg(PS2_CMD_SET_SAMPLE_RATE, 200)) return DevMouse;
    if (!CommandArg(PS2_CMD_SET_SAMPLE_RATE, 80)) return DevMouse;

    device_id = ReadID();
    if (device_id == PS2_ID_EXPLORER) {
        has_scroll = true;
        has_xbuttons = true;
        packet_len = 4;
        SerialLogger::Log("Mouse: IntelliMouse Explorer detected (5-button)\r\n");
        return DevMouse;
    } else {
        SerialLogger::Log("Mouse: Standard PS/2 mouse\r\n");
        return DevMouse;
    }
}

void Mouse::DetectExtendedCapabilities() {
    device_capabilities = 0;
    
    // extended capabilities are reported as fixed values here. real hardware would need its
    // own detection.
    
    // simulate some common capabilities
    device_capabilities |= 0x01; // basic movement
    device_capabilities |= 0x02; // scroll wheel
    device_capabilities |= 0x04; // extra buttons
    
    // check for high dpi support (simulated)
    if (device_type == DevMouse) {
        device_capabilities |= 0x08; // high dpi
        device_capabilities |= 0x10; // adjustable dpi
    }
}

bool Mouse::HasCapability(uint32_t capability_flag) {
    return (device_capabilities & capability_flag) != 0;
}

void Mouse::PrintDeviceInfo() {
    SerialLogger::Log("Mouse Device Info:\r\n");
    SerialLogger::Log("  Type: ");
    switch (device_type) {
        case DevMouse: SerialLogger::Log("Mouse\r\n"); break;
        case DevTouchpad: SerialLogger::Log("Touchpad\r\n"); break;
        default: SerialLogger::Log("Unknown\r\n"); break;
    }
    
    SerialLogger::Log("  Capabilities: ");
    SerialLogger::LogHex(device_capabilities);
    SerialLogger::Log("\r\n");
    
    SerialLogger::Log("  DPI Profile: ");
    SerialLogger::LogDec(dpi_profiles[current_dpi_profile]);
    SerialLogger::Log(" (profile ");
    SerialLogger::LogDec(current_dpi_profile);
    SerialLogger::Log(")\r\n");
    
    SerialLogger::Log("  Polling Rate: ");
    SerialLogger::LogDec(polling_rate_hz);
    SerialLogger::Log("Hz\r\n");
}

void Mouse::SetRawInput(bool enable) {
    raw_input_enabled = enable;
    SerialLogger::Log("Mouse: Raw input ");
    SerialLogger::Log(enable ? "enabled" : "disabled");
    SerialLogger::Log("\r\n");
}

void Mouse::SetHighPrecision(bool enable) {
    high_precision_enabled = enable;
    
    if (enable) {
        // try to set 1000hz sample rate for high precision
        WriteMouse(0xF3); ExpectAck(50000);
        WriteMouse(200); ExpectAck(50000);
        SerialLogger::Log("Mouse: High precision enabled\r\n");
    } else {
        // set standard sample rate
        WriteMouse(0xF3); ExpectAck(50000);
        WriteMouse(100); ExpectAck(50000);
        SerialLogger::Log("Mouse: High precision disabled\r\n");
    }
}

void Mouse::SetDPIScaling(uint16_t dpi_x, uint16_t dpi_y) {
    dpi_scale_x = dpi_x;
    dpi_scale_y = dpi_y;
    
    SerialLogger::Log("Mouse: DPI scaling set to ");
    SerialLogger::LogDec(dpi_x);
    SerialLogger::Log("x");
    SerialLogger::LogDec(dpi_y);
    SerialLogger::Log("\r\n");
}

void Mouse::SetPollingRate(uint16_t hz) {
    polling_rate_hz = hz;
    
    // convert to sample rate command
    uint8_t rate_val = 100; // default
    if (hz >= 1000) rate_val = 200;
    else if (hz >= 500) rate_val = 150;
    else if (hz >= 250) rate_val = 120;
    else rate_val = 100;
    
    WriteMouse(0xF3); // set sample rate
    ExpectAck(50000);
    WriteMouse(rate_val);
    ExpectAck(50000);
    
    SerialLogger::Log("Mouse: Polling rate set to ");
    SerialLogger::LogDec(hz);
    SerialLogger::Log("Hz\r\n");
}

uint16_t Mouse::GetPollingRate() {
    return polling_rate_hz;
}

void Mouse::SetDPIProfile(uint8_t profile_num, uint16_t dpi) {
    if (profile_num < 5) {
        dpi_profiles[profile_num] = dpi;
        SerialLogger::Log("Mouse: DPI profile ");
        SerialLogger::LogDec(profile_num);
        SerialLogger::Log(" set to ");
        SerialLogger::LogDec(dpi);
        SerialLogger::Log("\r\n");
    }
}

void Mouse::SwitchDPIProfile(uint8_t profile_num) {
    if (profile_num < 5) {
        current_dpi_profile = profile_num;
        SetDPIScaling(dpi_profiles[profile_num], dpi_profiles[profile_num]);
        SerialLogger::Log("Mouse: Switched to DPI profile ");
        SerialLogger::LogDec(profile_num);
        SerialLogger::Log(" (");
        SerialLogger::LogDec(dpi_profiles[profile_num]);
        SerialLogger::Log(" DPI)\r\n");
    }
}

uint8_t Mouse::GetCurrentDPIProfile() {
    return current_dpi_profile;
}

void Mouse::SetAccelerationCurve(uint8_t curve_type) {
    acceleration_curve = curve_type;
    SerialLogger::Log("Mouse: Acceleration curve set to ");
    SerialLogger::LogDec(curve_type);
    SerialLogger::Log("\r\n");
}

const Mouse::PerformanceStats& Mouse::GetPerformanceStats() {
    return perf_stats;
}

void Mouse::Poll() {
    if (PollVirtualBoxAbsolute()) {
        FlushPendingMotion();   // deliver coalesced motion/wheel - see below
        FlushOutput();
        return;
    }
    if (PollVMwareAbsolute()) {
        // vmware and vbox absolute paths must flush motion here before returning;
        // pure cursor motion with no button edge only reaches the gui through FlushPendingMotion().
        FlushPendingMotion();
        FlushOutput();
        return;
    }
    if (!ps2_poll_enabled) {
        // If PS/2 init failed we still need to drain auxiliary bytes so they
        // do not keep the shared 8042 output buffer permanently occupied and
        // starve keyboard polling in the GUI loop.
        FlushPendingMotion();   // a usb absolute pointer's wheel/motion still needs delivery
        FlushOutput();
        return;
    }

    // limit loop to prevent hanging if controller is spamming status but no data
    int loop_limit = virtualbox_compat_mode ? VBOX_MOUSE_POLL_LIMIT : DEFAULT_MOUSE_POLL_LIMIT;
    while (loop_limit-- > 0) {
        uint8_t st = In(0x64);
        if (!((st & 0x01) && (st & 0x20))) {
            // VirtualBox can split packet bytes across tightly-spaced IRQs.
            if (!(virtualbox_compat_mode && pkt_i != 0)) break;

            int spins = VBOX_PACKET_COALESCE_SPINS;
            while (spins-- > 0) {
                asm volatile("pause");
                st = In(0x64);
                if ((st & 0x01) && (st & 0x20)) {
                    break;
                }
            }

            if (!((st & 0x01) && (st & 0x20))) break;
        }
        uint8_t v = In(0x60);
        
        // synchronization: ensure first byte of packet has bit 3 set (for standard ps/2 and intellimouse)
        if (pkt_i == 0 && !abs_mode && (packet_len == 3 || packet_len == 4)) {
            if (!is_valid_relative_packet_start(v)) {
                perf_stats.precision_errors++;
                continue;
            }
        }

        pkt[pkt_i++] = v;
        if (pkt_i >= packet_len) {
            uint8_t packet_bytes = pkt_i;
            pkt_i = 0;
            uint8_t b = pkt[0];
            if (!abs_mode && packet_len <= 4) {
                if (!is_valid_relative_packet_start(b)) {
                    perf_stats.precision_errors++;
                    pkt_i = recover_relative_packet_sync(pkt, packet_bytes);
                    prev_buttons = buttons;
                    continue;
                }
            }
            perf_stats.packets_processed++;
            int dx_full = 0;
            int dy_full = 0;
            int8_t dz = 0;
            if (!abs_mode && (packet_len == 3 || packet_len == 4)) {
                if (b & 0x40) {
                    // X overflow - host saw a delta too big to encode. Drop the
                    // axis rather than guess; otherwise we'd jam the cursor at
                    // an edge.
                    dx_full = 0;
                } else {
                    dx_full = (int)pkt[1] - (int)((b << 4) & 0x100);
                }
                if (b & 0x80) {
                    dy_full = 0;
                } else {
                    dy_full = (int)pkt[2] - (int)((b << 3) & 0x100);
                }
            } else {
                // Absolute / 6-byte protocols re-derive m_dx/m_dy below from
                // ax/ay diffs, so the legacy int8_t cast is fine as a stub.
                dx_full = (int)(int8_t)pkt[1];
                dy_full = (int)(int8_t)pkt[2];
            }
            int8_t dx = (int8_t)(dx_full < -128 ? -128 : (dx_full > 127 ? 127 : dx_full));
            int8_t dy = (int8_t)(dy_full < -128 ? -128 : (dy_full > 127 ? 127 : dy_full));
            (void)dx; (void)dy;
            uint8_t xbtn = 0;
            if (packet_len == 4) {
                if (has_xbuttons) { xbtn = (uint8_t)((pkt[3] & 0x10 ? 0x10 : 0) | (pkt[3] & 0x20 ? 0x20 : 0)); }
                int8_t z4 = (int8_t)(pkt[3] & 0x0F);
                if (pkt[3] & 0x08) z4 |= 0xF0;
                // the ps/2 z byte is positive for wheel DOWN; a kurono wheel
                // event is positive for wheel UP, as the usb hid path reports it
                // and the native apps and the wayland forward read it.
                dz = (int8_t)(-z4);
                if (invert_scroll) dz = (int8_t)(-dz);
            } else if (packet_len == 6) {
                if (!abs_mode) {
                    uint8_t z = pkt[4];
                    if (z == 0xFF) dz = 1; else if (z == 0x01) dz = -1; else dz = 0;   // raw +down to +up
                    if (invert_scroll) dz = (int8_t)(-dz);
                }
            }
            uint8_t hw_buttons;
            if (abs_mode && packet_len == 6) {
                if (abs_proto == 1) { hw_buttons = 0; if (pkt[2] & 0x08) hw_buttons |= 0x01; if (pkt[2] & 0x04) hw_buttons |= 0x02; } else { hw_buttons = 0; if (pkt[3] & 0x01) hw_buttons |= 0x01; if (pkt[3] & 0x02) hw_buttons |= 0x02; if (pkt[3] & 0x04) hw_buttons |= 0x04; }
            } else {
                hw_buttons = (uint8_t)((b & 0x07) | xbtn);
            }
            uint8_t new_buttons = MapButtons(hw_buttons);
            bool left = (new_buttons & 0x01) != 0;
            bool right = (new_buttons & 0x02) != 0;
            if (left && !left_down) {
                NotePress(mx, my);
                SerialLogger::Log("Mouse: Left Click\r\n");
            }
            static bool right_down = false;
            if (right && !right_down) {
                right_clicked = true;
                SerialLogger::Log("Mouse: Right Click\r\n");
            }
            right_down = right;
            left_down = left;
            buttons = new_buttons;
            lastx = mx; lasty = my;
            int m_dx;
            int m_dy;
            if (abs_mode && packet_len == 6) {
                int ax = 0, ay = 0, az = 0;
                if (abs_proto == 1) { ax = (((int)(pkt[0] & 0x07)) << 7) | (int)(pkt[1] & 0x7F); ay = (((int)(pkt[3] & 0x07)) << 7) | (int)(pkt[4] & 0x7F); az = (int)(pkt[5] & 0x7F); }
                else { ax = (((int)((pkt[2] & 0xF0) >> 4)) << 7) | (int)(pkt[1] & 0x7F); ay = (((int)((pkt[3] & 0x70) >> 4)) << 7) | (int)(pkt[4] & 0x7F); az = (int)(pkt[5] & 0x7F); }
                m_dx = (ax - last_absx); m_dy = (ay - last_absy); last_absx = ax; last_absy = ay;
                dx = (int8_t)m_dx; dy = (int8_t)m_dy; dz = (int8_t)az;
                if (ax > abs_maxx) abs_maxx = ax;
                if (ay > abs_maxy) abs_maxy = ay;
                int pr = az;
                if (palm_threshold && pr >= (int)palm_threshold) { prev_buttons = new_buttons; continue; }
                bool near_edge = edge_scroll && abs_maxx && (ax > abs_maxx - (abs_maxx / 12));
                bool do_scroll = near_edge || (two_finger_scroll && ((pkt[2] & 0x01) != 0));
                if (do_scroll) {
                    int s = m_dy + scroll_rest;
                    int steps = s / 32;
                    scroll_rest = s - steps * 32;
                    if (steps) {
                        int dzv = steps;
                        if (invert_scroll) dzv = -dzv;
                        pending_wheel_dz += dzv;
                    }
                    prev_buttons = new_buttons;
                    continue;
                }
            } else {
                // speed_mul is a small linear scaler; keep separate from
                // pointer-acceleration which is applied below.
                m_dx = dx_full * (int)speed_mul;
                m_dy = dy_full * (int)speed_mul;
            }
            if (deadzone_px) {
                int dz_px = (int)deadzone_px;
                if (m_dx > -dz_px && m_dx < dz_px) m_dx = 0;
                if (m_dy > -dz_px && m_dy < dz_px) m_dy = 0;
            }
            if (sensitivity_mul > 1) {
                m_dx *= (int)sensitivity_mul;
                m_dy *= (int)sensitivity_mul;
            }

            // Sub-pixel pointer acceleration in Q8. The legacy accel_mul stays
            // available as a coarse user multiplier on top of the curve.
            int32_t ax_q8 = apply_pointer_accel_q8(m_dx);
            int32_t ay_q8 = apply_pointer_accel_q8(m_dy);
            if (accel_mul > 1) {
                ax_q8 *= (int32_t)accel_mul;
                ay_q8 *= (int32_t)accel_mul;
            }

            // Accumulate sub-pixel residue so slow motion still moves the
            // cursor over consecutive packets instead of being rounded away.
            subpixel_x_q8 += ax_q8;
            subpixel_y_q8 += ay_q8;
            int32_t step_x = subpixel_x_q8 / 256;
            int32_t step_y = subpixel_y_q8 / 256;
            subpixel_x_q8 -= step_x * 256;
            subpixel_y_q8 -= step_y * 256;

            int w = Graphics::GetWidth(); int h = Graphics::GetHeight();
            if (w < 1) w = 1; if (h < 1) h = 1;

            int64_t target_x = (int64_t)mx + (int64_t)step_x;
            int64_t target_y = (int64_t)my - (int64_t)step_y; // PS/2: +y = up
            if (target_x < 0) target_x = 0;
            if (target_y < 0) target_y = 0;
            if (target_x > w - 1) target_x = w - 1;
            if (target_y > h - 1) target_y = h - 1;

            if (!smooth_inited) smooth_inited = true;

            int new_mx = (int)target_x;
            int new_my = (int)target_y;
            Outputs::Constrain(&new_mx, &new_my);   // stay inside a live output
            int delivered_dx = new_mx - mx;
            int delivered_dy = my - new_my; // positive = up, mirrors PS/2 convention
            mx = new_mx;
            my = new_my;
            if (cursor_visible && IntelAccel::Enabled()) IntelAccel::CursorUpdate(mx, my);
            if (cursor_visible && auto_draw && (delivered_dx || delivered_dy)) {
                ClearAt(lastx, lasty);
                DrawAt(mx, my);
            }
            if (delivered_dx || delivered_dy) {
                Mouse::Show();
                UiDiag::NoteMotion();
            }
            uint64_t ts = TimeManager::NowUTC().us;
            if (delivered_dx || delivered_dy) {
                pending_motion_dx += delivered_dx;
                pending_motion_dy += delivered_dy;
                pending_motion_dirty = true;
                perf_stats.events_generated++;
            }
            if (!abs_mode && dz) {
                pending_wheel_dz += dz;
            }
            uint8_t changed = (uint8_t)(new_buttons ^ prev_buttons);
            if (changed) {
                if (pending_motion_dirty) {
                    Event me{};
                    me.type = 0; me.x = mx; me.y = my;
                    me.dx = pending_motion_dx; me.dy = pending_motion_dy;
                    me.buttons = new_buttons; me.time_us = ts;
                    RingPush(me);
                    pending_motion_dx = pending_motion_dy = 0;
                    pending_motion_dirty = false;
                }
                for (int i = 0; i < 5; i++) {
                    uint8_t mask = (i == 0 ? 0x01 : i == 1 ? 0x02 : i == 2 ? 0x04 : i == 3 ? 0x08 : 0x10);
                    if (changed & mask) {
                        Event e{};
                        e.type = (uint8_t)((new_buttons & mask) ? 1 : 2);
                        e.x = mx; e.y = my;
                        e.button = (uint8_t)i;
                        e.buttons = new_buttons; e.time_us = ts;
                        RingPush(e);
                    }
                }
            }
            prev_buttons = new_buttons;
        }
    }

    // Flush the per-tick coalesced motion and wheel deltas.
    FlushPendingMotion();
}

// push the per-tick coalesced pointer motion + wheel deltas into the event
// ring. shared by the ps/2 path (end of Poll) and the vmware/vbox absolute
// paths (which return early) so pure cursor motion is delivered either way.
void Mouse::FlushPendingMotion() {
    if (pending_motion_dirty || pending_wheel_dz) {
        uint64_t ts = TimeManager::NowUTC().us;
        if (pending_motion_dirty) {
            Event e{};
            e.type = 0; e.x = mx; e.y = my;
            e.dx = pending_motion_dx; e.dy = pending_motion_dy;
            e.buttons = buttons; e.time_us = ts;
            RingPush(e);
            pending_motion_dx = pending_motion_dy = 0;
            pending_motion_dirty = false;
        }
        if (pending_wheel_dz) {
            Event e{};
            e.type = 3; e.x = mx; e.y = my; e.dz = pending_wheel_dz;
            e.buttons = buttons; e.time_us = ts;
            RingPush(e);
            pending_wheel_dz = 0;
        }
    }
}

void Mouse::Out(uint16_t p, uint8_t v) { __asm__ __volatile__("outb %0, %1" : : "a"(v), "Nd"(p)); }
uint8_t Mouse::In(uint16_t p) { uint8_t r; __asm__ __volatile__("inb %1, %0" : "=a"(r) : "Nd"(p)); return r; }
bool Mouse::WaitInputBufferClear(int timeout_us) {
    int t = timeout_us;
    while (t-- > 0) {
        if (!(In(0x64) & 0x02)) return true;
        __asm__ __volatile__("pause");
    }
    return false;
}
bool Mouse::ReadAuxByte(uint8_t& value, int timeout_us) {
    int t = timeout_us;
    while (t-- > 0) {
        uint8_t st = In(0x64);
        if (!(st & 0x01)) {
            __asm__ __volatile__("pause");
            continue;
        }
        uint8_t b = In(0x60);
        if (st & 0x20) {
            value = b;
            return true;
        }
    }
    return false;
}
void Mouse::WriteCmd(uint8_t c) {
    if (WaitInputBufferClear(200000)) Out(0x64, c);
}
void Mouse::WriteMouse(uint8_t c) {
    if (!WaitInputBufferClear(200000)) return;
    Out(0x64, 0xD4);
    if (!WaitInputBufferClear(200000)) return;
    Out(0x60, c);
}
bool Mouse::SendMouseByteAwaitAck(uint8_t value, int timeout_us, int max_attempts) {
    for (int attempt = 0; attempt < max_attempts; attempt++) {
        WriteMouse(value);
        int t = timeout_us;
        while (t-- > 0) {
            uint8_t reply = 0;
            if (!ReadAuxByte(reply, 1)) {
                __asm__ __volatile__("pause");
                continue;
            }
            if (reply == PS2_RET_ACK) return true;
            if (reply == PS2_RET_NAK) break;
            if (reply == PS2_RET_BAT || reply == PS2_ID_STANDARD ||
                reply == PS2_ID_INTELLIMOUSE || reply == PS2_ID_EXPLORER) {
                // Linux's libps2 path treats BAT/ID bytes as distinct from ACK
                // handling. Skip these stale probe/reset bytes instead of
                // classifying the whole command as failed immediately.
                continue;
            }
            if (reply == PS2_RET_ERR) return false;
            SerialLogger::Log("Mouse: Expected ACK, got ");
            SerialLogger::LogHex(reply);
            SerialLogger::Log("\r\n");
        }
    }
    return false;
}
bool Mouse::ExpectAck(int timeout_us) {
    int t = timeout_us;
    while (t-- > 0) {
        uint8_t reply = 0;
        if (!ReadAuxByte(reply, 1)) {
            __asm__ __volatile__("pause");
            continue;
        }
        if (reply == PS2_RET_ACK) return true;
        if (reply == PS2_RET_BAT || reply == PS2_ID_STANDARD ||
            reply == PS2_ID_INTELLIMOUSE || reply == PS2_ID_EXPLORER) {
            continue;
        }
        if (reply == PS2_RET_NAK || reply == PS2_RET_ERR) return false;
        SerialLogger::Log("Mouse: Expected ACK, got ");
        SerialLogger::LogHex(reply);
        SerialLogger::Log("\r\n");
    }
    return false;
}
bool Mouse::ReadControllerConfig(uint8_t& cfg) {
    if (!WaitInputBufferClear(200000)) return false;
    // drain every stale output byte (keyboard acks included -- FlushOutput
    // only drains aux-tagged bytes) before asking for the ccb: the first
    // non-aux byte after cmd 0x20 is taken as the config, so a leftover
    // keyboard ack (0xfa) gets misread as the ccb and written back with
    // bit4 set = keyboard clock disabled. seen on qemu/whpx.
    for (int i = 0; i < 64; i++) {
        if (!(In(0x64) & 0x01)) break;
        (void)In(0x60);
    }
    Out(0x64, 0x20);
    int t = 200000;
    while (t-- > 0) {
        uint8_t st = In(0x64);
        if (!(st & 0x01)) {
            __asm__ __volatile__("pause");
            continue;
        }
        uint8_t v = In(0x60);
        if (st & 0x20) continue;
        cfg = v;
        return true;
    }
    return false;
}
bool Mouse::WriteControllerConfig(uint8_t cfg) {
    if (!WaitInputBufferClear(200000)) return false;
    Out(0x64, 0x60);
    if (!WaitInputBufferClear(200000)) return false;
    Out(0x60, cfg);
    return true;
}
bool Mouse::ResetDevice(uint8_t& device_id) {
    device_id = 0;
    if (!SendMouseByteAwaitAck(PS2_CMD_RESET, 200000, 2)) return false;
    uint8_t reply = 0;
    bool saw_bat = false;
    if (ReadAuxByte(reply, 400000)) {
        if (reply == PS2_RET_BAT) {
            saw_bat = true;
            uint8_t maybe_id = 0;
            if (ReadAuxByte(maybe_id, 150000)) device_id = maybe_id;
        } else if (reply == PS2_ID_STANDARD || reply == PS2_ID_INTELLIMOUSE || reply == PS2_ID_EXPLORER) {
            saw_bat = true;
            device_id = reply;
        }
    }
    return saw_bat;
}
bool Mouse::CommandArg(uint8_t cmd, uint8_t arg) {
    if (!SendMouseByteAwaitAck(cmd, 100000, 2)) return false;
    return SendMouseByteAwaitAck(arg, 100000, 2);
}
uint8_t Mouse::ReadID() {
    for (int attempt = 0; attempt < 2; attempt++) {
        WriteMouse(PS2_CMD_GET_ID);
        int t = 100000;
        bool saw_ack = false;
        while (t-- > 0) {
            uint8_t reply = 0;
            if (!ReadAuxByte(reply, 1)) {
                __asm__ __volatile__("pause");
                continue;
            }
            if (reply == PS2_RET_ACK) {
                saw_ack = true;
                continue;
            }
            if (reply == PS2_RET_NAK) break;
            if (reply == PS2_RET_BAT) continue;
            if (reply == PS2_ID_STANDARD || reply == PS2_ID_INTELLIMOUSE || reply == PS2_ID_EXPLORER) {
                return reply;
            }
            if (saw_ack) return reply;
        }
    }
    return PS2_ID_STANDARD;
}
void Mouse::FlushOutput() { for (int i = 0; i < 2048; i++) { uint8_t st = In(0x64); if (!((st & 0x01) && (st & 0x20))) break; (void)In(0x60); } }

uint32_t Mouse::BgAt(int x, int y) { (void)x; (void)y; return 0xFF000000; }

// last position the software cursor was drawn at, so a damage-only wallpaper
// pass can repaint under it even if the input loop missed the old rect.
static int g_sw_cur_x = -1, g_sw_cur_y = -1;

void Mouse::DamageCursor(int x, int y) {
    // a real pointing device marks cursor_visible on its first report (Mouse::Show
    // in the input handlers), so this gate does not hide the damage on a usb-only
    // machine where the ps/2 port is dead.
    if (!cursor_visible) return;
    Graphics::MarkDirty(x - 1, y - 1, 14, 18);
    UiDiag::NoteCursorDamage();
}

bool Mouse::LastSoftwarePos(int& x, int& y) {
    if (g_sw_cur_x < 0) return false;
    x = g_sw_cur_x; y = g_sw_cur_y;
    return true;
}

// incremented every time the arrow is drawn somewhere new.
static unsigned int g_sw_moves = 0;
unsigned int Mouse::SoftwareMoveSeq() { return g_sw_moves; }

void Mouse::DamageLastSoftware() {
    if (g_sw_cur_x < 0) return;
    // a stationary arrow sits on top of the frame and needs no wallpaper
    // repaint under it; only a moved one can leave a stale copy behind.
    if (g_sw_cur_x == mx && g_sw_cur_y == my) return;
    DamageCursor(g_sw_cur_x, g_sw_cur_y);
}

void Mouse::ClearAt(int x, int y) {
    // a hardware cursor is not in the framebuffer, so there is nothing to
    // erase; hiding it is enough. when it is not active this stays the old
    // software restore.
    if (IntelAccel::CursorUpdate(-1, -1)) { g_sw_cur_x = g_sw_cur_y = -1; return; }
    DamageCursor(x, y);
    GUI::DrawRegion(x, y, 12, 16);
    if (g_sw_cur_x >= x - 1 && g_sw_cur_x <= x + 13 && g_sw_cur_y >= y - 1 && g_sw_cur_y <= y + 17)
        g_sw_cur_x = g_sw_cur_y = -1;
}

// the 16x12 software arrow: 1 = black outline, 2 = white fill.
static const uint8_t kCursorBitmap[16][12] = {
    {1,1,0,0,0,0,0,0,0,0,0,0},
    {1,2,1,0,0,0,0,0,0,0,0,0},
    {1,2,2,1,0,0,0,0,0,0,0,0},
    {1,2,2,2,1,0,0,0,0,0,0,0},
    {1,2,2,2,2,1,0,0,0,0,0,0},
    {1,2,2,2,2,2,1,0,0,0,0,0},
    {1,2,2,2,2,2,2,1,0,0,0,0},
    {1,2,2,2,2,2,2,2,1,0,0,0},
    {1,2,2,2,2,2,2,2,2,1,0,0},
    {1,2,2,2,2,2,1,1,1,1,0,0},
    {1,2,2,1,2,2,1,0,0,0,0,0},
    {1,2,1,0,1,2,2,1,0,0,0,0},
    {1,1,0,0,1,2,2,1,0,0,0,0},
    {0,0,0,0,0,1,2,2,1,0,0,0},
    {0,0,0,0,0,1,2,2,1,0,0,0},
    {0,0,0,0,0,0,1,1,0,0,0,0}
};

static uint32_t g_cur_line = 0xFF000000u, g_cur_fill = 0xFFFFFFFFu;
void Mouse::SetCursorColors(uint32_t line, uint32_t fill) {
    if (line == g_cur_line && fill == g_cur_fill) return;
    g_cur_line = line; g_cur_fill = fill;
    IntelAccel::CursorColors(line, fill);
}

void Mouse::DrawAt(int x, int y) {
    // the intel display engine can own the pointer as a hardware plane. the
    // hook only exists when kurono.igpu.accel=1 and a self-test passed, so
    // with the flag off this changes nothing.
    if (IntelAccel::Enabled()) {
        if (!cursor_visible) { IntelAccel::CursorVisible(false); return; }
        if (IntelAccel::CursorUpdate(x, y)) { g_sw_cur_x = g_sw_cur_y = -1; return; }
    }
    // magnifier on: the arrow must not enter the zoom source; the present
    // paints it sharp into the final picture (DrawAtDirect).
    if (Magnifier::Active()) { g_sw_cur_x = g_sw_cur_y = -1; return; }
    if (!cursor_visible) return;

    for(int cy=0; cy<16; cy++) {
        for(int cx=0; cx<12; cx++) {
            uint8_t p = kCursorBitmap[cy][cx];
            if (p == 1) Graphics::DrawPixel(x+cx, y+cy, g_cur_line);
            else if (p == 2) Graphics::DrawPixel(x+cx, y+cy, g_cur_fill);
        }
    }
    UiDiag::NoteCursorDraw();
    // only the vacated pixels need a repaint: the arrow itself is drawn on
    // top of the new frame. damaging the current spot on every frame kept an
    // idle desktop producing damage with the pointer at rest.
    if (g_sw_cur_x >= 0 && (g_sw_cur_x != x || g_sw_cur_y != y)) DamageCursor(g_sw_cur_x, g_sw_cur_y);
    if (g_sw_cur_x != x || g_sw_cur_y != y) g_sw_moves++;
    g_sw_cur_x = x;
    g_sw_cur_y = y;
}

// draw the arrow straight into an explicit 32bpp buffer (the magnifier's final
// picture). no damage bookkeeping: the present already decides what it writes.
// a hardware cursor plane, when active, owns the pointer instead.
void Mouse::DrawAtDirect(uint8_t* dst, uint32_t pitch, int x, int y) {
    if (!dst || !cursor_visible) return;
    if (IntelAccel::Enabled()) return;
    int w = Graphics::GetWidth(), h = Graphics::GetHeight();
    for (int cy = 0; cy < 16; cy++) {
        int py = y + cy;
        if (py < 0 || py >= h) continue;
        for (int cx = 0; cx < 12; cx++) {
            uint8_t p = kCursorBitmap[cy][cx];
            if (!p) continue;
            int px = x + cx;
            if (px < 0 || px >= w) continue;
            *(uint32_t*)(dst + (size_t)py * pitch + (size_t)px * 4) = (p == 1) ? g_cur_line : g_cur_fill;
        }
    }
    UiDiag::NoteCursorDraw();
}

// gfx bench (kurono.gfxbench=1 / shell gfxbench): a synthetic left button so
// the bench can drive a real titlebar drag through the normal input path.
// off unless the bench is running.
static bool g_bench_btn_on = false, g_bench_btn_left = false, g_bench_btn_click = false;
void Mouse::BenchButton(bool on, bool left, bool click) {
    g_bench_btn_on = on;
    g_bench_btn_left = left;
    if (click) g_bench_btn_click = true;
    if (!on) g_bench_btn_click = false;
}

void Mouse::BenchRightClick() { right_clicked = true; }

void Mouse::NotePress(int x, int y) {
    uint8_t h = __atomic_load_n(&g_press_head, __ATOMIC_RELAXED);
    uint8_t t = __atomic_load_n(&g_press_tail, __ATOMIC_ACQUIRE);
    if ((uint8_t)(h - t) >= 8) return;
    g_press[h & 7] = Press{ x, y, (uint32_t)Timer::GetRealMs() };
    __atomic_store_n(&g_press_head, (uint8_t)(h + 1), __ATOMIC_RELEASE);
}
static bool press_waiting() {
    return __atomic_load_n(&g_press_head, __ATOMIC_ACQUIRE) != __atomic_load_n(&g_press_tail, __ATOMIC_RELAXED);
}
bool Mouse::ClickAt(int& x, int& y) { x = g_click_x; y = g_click_y; return true; }
uint32_t Mouse::PressMs() { return g_press_ms ? g_press_ms : (uint32_t)Timer::GetRealMs(); }
void Mouse::DropClicks() { __atomic_store_n(&g_press_tail, __atomic_load_n(&g_press_head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE); }
bool Mouse::LeftClicked() {
    if (g_bench_btn_on) {
        bool r = g_bench_btn_click; g_bench_btn_click = false; DropClicks();
        if (r) { g_click_x = mx; g_click_y = my; g_press_ms = (uint32_t)Timer::GetRealMs(); }
        return r;
    }
    while (press_waiting()) {
        uint8_t t = __atomic_load_n(&g_press_tail, __ATOMIC_RELAXED);
        Press p = g_press[t & 7];
        __atomic_store_n(&g_press_tail, (uint8_t)(t + 1), __ATOMIC_RELEASE);
        if ((uint32_t)Timer::GetRealMs() - p.ms > PRESS_STALE_MS) continue;
        g_click_x = p.x; g_click_y = p.y; g_press_ms = p.ms;
        return true;
    }
    return false;
}
bool Mouse::RightClicked() { bool r = right_clicked; right_clicked = false; return r; }
bool Mouse::IsLeftDown() { return g_bench_btn_on ? g_bench_btn_left : left_down; }
bool Mouse::HasButtonEdge() { return press_waiting() || right_clicked || g_bench_btn_click; }
bool Mouse::IsOperational() { return ps2_poll_enabled || vbox_vmmdev_available || vmware_available; }
void Mouse::ForceRedraw() { if(auto_draw) DrawAt(mx, my); }
bool Mouse::HasEvent() {
    uint16_t h = __atomic_load_n(&ev_head, __ATOMIC_ACQUIRE);
    uint16_t t = __atomic_load_n(&ev_tail, __ATOMIC_RELAXED);
    return h != t;
}
Mouse::Event Mouse::GetEvent() {
    uint16_t h = __atomic_load_n(&ev_head, __ATOMIC_ACQUIRE);
    uint16_t t = __atomic_load_n(&ev_tail, __ATOMIC_RELAXED);
    if (h == t) { Event empty{}; return empty; }
    Event e = events[t & 255];
    if (e.type == 1 && e.button == 0) g_press_ms = e.ms;   // the press being handled
    __atomic_store_n(&ev_tail, (uint16_t)((t + 1) & 255), __ATOMIC_RELEASE);
    return e;
}
void Mouse::Show() { if (!cursor_visible) { cursor_visible = true; IntelAccel::CursorVisible(true); if(auto_draw) DrawAt(mx, my); } }
void Mouse::Hide() { if (cursor_visible) { cursor_visible = false; IntelAccel::CursorVisible(false); if(auto_draw) ClearAt(mx, my); } }
void Mouse::SetSpeed(uint16_t mul) { speed_mul = mul ? mul : 1; }
void Mouse::SetInvertScroll(bool inv) { invert_scroll = inv; }
void Mouse::GetPosition(int& x, int& y) { x = mx; y = my; }
void Mouse::SetAutoDraw(bool enable) { auto_draw = enable; }
void Mouse::SetTapToClick(bool en) { tap_to_click = en; }
void Mouse::SetTwoFingerScroll(bool en) { two_finger_scroll = en; }
void Mouse::SetEdgeScroll(bool en) { edge_scroll = en; }
void Mouse::SetPalmRejection(uint8_t thr) { palm_threshold = thr; }
void Mouse::SetAcceleration(uint16_t mul) { accel_mul = mul ? mul : 1; }
void Mouse::SetDeadzone(uint8_t px) { deadzone_px = px; }
void Mouse::SetSensitivity(uint16_t mul) { sensitivity_mul = mul ? mul : 1; }
void Mouse::SetNaturalScroll(bool en) { natural_scroll = en; invert_scroll = en; }
void Mouse::SetButtonMap(uint8_t left, uint8_t right, uint8_t middle, uint8_t x1, uint8_t x2) { map_left = left; map_right = right; map_middle = middle; map_x1 = x1; map_x2 = x2; }
Mouse::DeviceType Mouse::GetDeviceType() { return device_type; }
uint8_t Mouse::MapButtons(uint8_t hw) {
    uint8_t r = 0;
    if (hw & map_left) r |= 0x01;
    if (hw & map_right) r |= 0x02;
    if (hw & map_middle) r |= 0x04;
    if (hw & map_x1) r |= 0x08;
    if (hw & map_x2) r |= 0x10;
    return r;
}
