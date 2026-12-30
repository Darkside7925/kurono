#pragma once
//  kurono warm os switch (docs/warmswitch/PROTOCOL.md): the kurono side of a
//  resident linux <-> kurono switch. everything here is behind boot flags
//  (kurono.ramwin, kurono.wdt, kurono.ws.*); a normal boot does not touch it.
//  this module owns the ram mailbox, the pch tco watchdog + its heartbeat, the
//  device freeze/thaw list, and the context-save jump trampoline.
#include "../kernel/types.h"

//  resumable boot-cpu context. the field order and size are fixed by the
//  offsets in boot/ws_trampoline.asm - do not reorder without updating both.
//  packed so the 10-byte gdtr/idtr do not shift the later offsets.
struct __attribute__((packed)) WsContext {
    uint64_t rsp, rbp, rbx, r12, r13, r14, r15;   // 0..48
    uint64_t rflags, rip;                          // 56, 64
    uint64_t cr0, cr3, cr4, cr8;                   // 72..96
    uint64_t efer, star, lstar, cstar, sfmask;     // 104..136
    uint64_t fsbase, gsbase, kgsbase, pat, tscaux; // 144..176
    uint8_t  gdtr[10];                             // 184 (limit+base)
    uint8_t  idtr[10];                             // 194
    uint8_t  pad[4];                               // 204 (align cs to 208)
    uint64_t cs, ss, ds, es, fs, gs, tr;           // 208..256
    uint64_t peer_retaddr;                         // 264: peer re-entry
    uint64_t resume;                               // 272: our resume entry
};

//  ram mailbox, in the first 4 kb of the first ramwin window. linux reads it
//  through /dev/mem. keep the layout in sync with PROTOCOL.md section 7.3.
struct __attribute__((packed)) WsMailbox {
    char     magic[8];        // "KWSMBOX1"
    uint32_t version;         // 1
    uint32_t seq;             // switch count
    uint32_t status;          // 1 running 2 switched 3 panic-return 4 wdt armed
    uint32_t wdt_secs;        // armed watchdog timeout
    uint64_t uptime_ms;       // at the last update
    uint64_t heartbeat_ms;    // last wsd pet
    uint64_t jump_back_entry; // linux return entry, 0 if unknown
    char     reason[256];     // free text
    char     result[1024];    // test result lines
};

enum WsStatus {
    WS_RUNNING      = 1,
    WS_SWITCHED     = 2,
    WS_PANIC_RETURN = 3,
    WS_WDT_ARMED    = 4,
};

//  a freeze/thaw participant. freeze() quiesces the device (stop dma, mask its
//  irqs) so the peer os can take it over; thaw() re-initialises it after a
//  re-entry. both run with irqs off, no scheduler, bounded. lower order freezes
//  first and thaws last.
struct WsDevice {
    const char* name;
    int         order;
    void      (*freeze)();
    void      (*thaw)();
};

namespace WarmSwitch {
    // parse kurono.wdt / kurono.ws.* and set up the mailbox. called once from
    // kernel_main after the pmm is up (the mailbox lives in a ramwin page). a
    // no-op when no warm-switch flag is present.
    void Init(const char* cmdline);

    // true when any warm-switch feature is active this boot.
    bool Active();

    // the ram mailbox, or nullptr when inactive.
    WsMailbox* Mailbox();

    // register a device with the freeze/thaw list (idempotent by name).
    void RegisterDevice(const WsDevice* dev);

    // run every device freeze in order / thaw in reverse.
    void FreezeDevices();
    void ThawDevices();

    // watchdog: arm the tco timer (kurono.wdt=SECS), pet it, disarm it. Arm
    // returns false if no usable tco was found or it is locked off.
    bool WdtArm(uint32_t secs);
    void WdtPet();
    void WdtDisarm();
    bool WdtArmed();
    uint16_t WdtPort();      // its registers when it can really reset the machine, else 0

    // the wsd heartbeat kernel process: pets the watchdog once a second while
    // the scheduler runs it and the desktop/scheduler clock is advancing.
    void StartHeartbeat();

    // record the linux jump-back entry parsed from the cmdline
    // (kexec_jump_back_entry=0x..). 0 = cold boot, no return path.
    void SetJumpBackEntry(uint64_t entry);
    uint64_t JumpBackEntry();

    // perform a switch back to the peer (or the built-in stub for the self
    // test). freezes devices, parks aps, saves context, jumps. returns when the
    // peer re-enters kurono. target_phys = the peer entry; 0 uses the stub. a
    // short status string is written to the mailbox + WSRESULT.TXT first.
    void SwitchTo(uint64_t target_phys, const char* status, const char* reason);

    // the self-test (kurono.ws.test=1): nvme write, freeze, stub jump, thaw,
    // nvme verify. logs [ws] lines, writes WSRESULT.TXT, optionally powers off.
    // runs as a kernel process off the gui loop.
    void RunSelfTest();

    // kurono.ws.autoback=N / kurono.ws.paniktest=1: spawn the wsauto kernel
    // process that switches back to linux N s after every entry (or panics
    // once). no-op without those flags.
    void StartAutoBack();

    // kexec jump entry: find the hpet through the acpi root (rsdp physical) and
    // clear its legacy replacement route, which linux leaves on and which
    // disconnects the pit from irq0. remembered for every re-entry and put back
    // on the way out. no-op without an hpet table.
    void HpetLegacyOff(uint64_t rsdp);

    // panic-return hook: called from the panic path when a jump-back entry is
    // known. writes the mailbox + result, quiesces dma, and jumps to linux
    // without the scheduler or heap. does not return if it succeeds.
    void PanicReturn(const char* reason);

    // flags for kernel_main, after Init().
    bool WsTestRequested();
    bool WdtOnBoot();
    uint32_t WdtSecs();
    bool PanicTestRequested();
}

// end of file.
