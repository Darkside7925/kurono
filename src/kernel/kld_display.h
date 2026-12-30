// the KLD display bridge is the kernel half of the DRM translator. A DRM container owns a display
// adapter and drives it with an unmodified upstream driver. This file makes that container's display
// an output backend of Kurono's graphics layer. The container writes its mode table into the shared
// ring and then issues KLD_OP_DISPLAY_MODES.

#pragma once
#include "types.h"

namespace KldDisplay {

constexpr uint32_t KLD_DISP_MAGIC   = 0x4B4C4431u;   // "KLD1"
constexpr uint32_t KLD_DISP_VERSION = 1u;

constexpr uint32_t KLD_DISP_MAX_MODES  = 32;
constexpr uint32_t KLD_DISP_DOWN_SLOTS = 8;
constexpr uint32_t KLD_DISP_MAX_RECTS  = 16;

// the scanout is xrgb8888, one contiguous broker allocation. the cap is the
// laptop's internal panel, 2560x1600 (4000 pages, 15.6 MiB): an eDP panel has
// one native mode, so a smaller cap filtered out the only mode and the bridge
// never attached. a client mode in the 4000-page vmap alias limit too. 4k
// (8100 pages) needs a phys list and is later work.
constexpr uint32_t KLD_DISP_CAP_W = 2560;
constexpr uint32_t KLD_DISP_CAP_H = 1600;
constexpr uint32_t KLD_DISP_SCANOUT_BYTES = KLD_DISP_CAP_W * KLD_DISP_CAP_H * 4u;
constexpr uint32_t KLD_DISP_SCANOUT_PAGES = KLD_DISP_SCANOUT_BYTES / 4096u;
constexpr uint32_t KLD_DISP_RING_PAGES    = 1u;

enum DownKind : uint32_t {
    DOWN_FRAME    = 1,
    DOWN_SET_MODE = 2,
    DOWN_EXIT     = 3,   // test hook: the container exits, the bridge restores
};

struct DispMode {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;        // bytes per line of the scanout
    uint32_t refresh_mhz;
    uint32_t flags;
};

struct DispRect {
    int32_t  x, y;
    uint32_t w, h;
};

struct DispDown {
    uint32_t seq;
    uint32_t kind;
    uint32_t generation;
    uint32_t nr;
    uint32_t mode_index;
    uint32_t pad0, pad1, pad2;
    DispRect rects[KLD_DISP_MAX_RECTS];
};

struct DispRing {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t generation;      // kernel writes
    volatile uint32_t current_mode;    // kernel writes
    volatile uint32_t mode_count;      // container writes
    volatile uint32_t modes_seq;       // container increments
    volatile uint32_t doorbell;        // kernel bumps + futex-wakes
    volatile uint32_t down_prod;       // kernel writes
    volatile uint32_t down_cons;       // container writes
    volatile uint32_t done_seq;        // container writes
    volatile uint32_t done_count;      // container accumulates
    volatile uint32_t hotplug_seq;     // container writes
    volatile uint32_t hotplug_status;
    volatile uint32_t error_code;
    uint32_t scanout_bytes;            // kernel writes
    uint32_t scanout_pages;
    uint32_t fuzz;                     // kernel writes: hostile-value test
    uint32_t stall;                    // kernel writes: container stops acking (test)
    uint32_t diepre;                   // kernel writes: container exits before setup (test)
    uint32_t attachloop;               // kernel writes: hostile DETACH/ATTACH loop (test)
    uint32_t modedelay;                // kernel writes: delay set_mode ack 1.5 s (test)
    uint32_t badcount;                 // kernel writes: hostile wrong-count attach test
    uint32_t setupfail;                // kernel writes: the next setup is forced to fail (test)
    uint32_t badunmap;                 // kernel writes: hostile munmap/madvise rig (test)
    DispMode modes[KLD_DISP_MAX_MODES];
    DispDown down[KLD_DISP_DOWN_SLOTS];
};

static_assert(sizeof(DispRing) <= KLD_DISP_RING_PAGES * 4096u,
              "KLD display ring must fit its one page");

// boot flag: off by default. pattern is the kernel pattern; mirror, extend and
// primary are the compositor modes.
enum Mode : uint32_t {
    MODE_OFF = 0,
    MODE_PATTERN,
    MODE_MIRROR,
    MODE_EXTEND,
    MODE_PRIMARY,
};

void BootInit(const char* boot_cmdline);
bool Wanted();
Mode GetMode();
const char* ModeName();

// kurono.kld.display.bench=1: start gfxbench once the desktop is on the
// container output (the boot bench would run before the container attaches).
//
bool DisplayBenchRequested();
// kurono.kld.display.badcount=1: the broker logs the pmm frame count for each
// refused wrong-count attach, so the log proves the refusal allocates nothing.
//
bool BadCountTest();
// kurono.kld.display.detachdelay=<ms>: rig, sleep this long between the exit
// state change and the bridge detach so the gui runs in that window.
int ExitDetachDelayMsForTest();
// kurono.kld.display.freedelay=<ms>: rig, hold the final free between two
// batches so the vmm teardown hook can run concurrently.
int FreeDelayMsForTest();

// broker-facing: the broker allocated + mapped the broker-owned frames. the
// kernel side reads both through the identity map.
int64_t AttachPrecheck();
int64_t Attach(uint32_t id, uint64_t as, uint64_t ring_phys,
               uint64_t scanout_phys, uint32_t scanout_pages);
// two-phase teardown: the broker removes the mapping (explicit) and calls this;
// the frames are only freed after the gui has presented two frames with the
// output removed.
void Detach(uint32_t id);
void DetachForRelease(uint32_t id);
int64_t ReportModes(uint64_t as);
int64_t Done(uint64_t as, uint32_t seq);
int64_t Hotplug(uint64_t as, uint32_t status);
int64_t Error(uint64_t as, uint32_t code);

// kernel self check of every value a container can send up.
void SelfCheck();

// the kernel pattern process (MODE_PATTERN). It draws the pattern and 120 moving-block
// frames into the scanout and counts flip-done.
void PatternEntry();

// The GUI loop calls this at a safe point every frame. It applies a pending mirror, extend
// or primary setup once the container has reported its modes, and it restores the firmware
// framebuffer if the container died.
void ApplyPendingDesktop();

// Asks the container for a mode in its reported list. The change goes through the ring and
// is applied only after DISPLAY_DONE. Returns false when the mode is not in the container's
// table or the bridge is not ready.
bool RequestMode(uint32_t w, uint32_t h);
// kurono.kld.display.setmode=WxH (test/rig hook).
bool SetModeRequested(uint32_t* w, uint32_t* h);
// test hook: make the container exit once (kill/restore path).
void RequestExitForTest();
// kld_auto's supervisor loop starts: a fresh attach budget for this boot.
void ResetAttachBudget();
// the killloop stress flag disables the supervisor's give-up (rig only).
bool RestartUnlimitedForTest();

// the compositor backend, used when the desktop is wired.
bool Ready();
uint32_t ModeWidth();
uint32_t ModeHeight();
uint32_t ModePitch();
// copy the compositor's damage rects into the scanout and post one frame.
// returns false when not attached/ready or a frame is already in flight. the
// caller keeps its own frame; this never blocks.
typedef struct { int x, y, w, h; } Rect;
bool PresentRects(const Rect* rects, int count, bool full, uint32_t* seq_out);

}  // namespace KldDisplay

// end of file.
