#include "load.h"
#include "hyper.h"
#include "ask_text.h"
#include "../drivers/disklog.h"
#include "../drivers/graphics.h"
#include "../drivers/hda.h"
#include "../drivers/intel_flip.h"
#include "../drivers/keyboard.h"
#include "../drivers/serial.h"
#include "../kernel/panic.h"
#include "../kernel/pmm.h"
#include "../kernel/time.h"
#include "../proc/scheduler.h"
#include "../security/action_table.h"
#include "../security/kcrypto.h"
#include "../system/user_mgmt.h"
#include "../ui/frame_pacer.h"
#include "../ui/notification.h"
// kurono's side of the hypervisor's own questions (hv_ask.cpp): names a number and a few
// letters, hears yes or no.

namespace {
const uint8_t g_order[12] = { 1, 2, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };     // rcx, rdx, rsi, rdi, r8..
volatile uint32_t g_one = 0;
uint32_t g_last_ms = 0;

void say(const char* a, uint64_t n, const char* b) { SerialLogger::Log("[hyper] "); SerialLogger::Log(a); SerialLogger::LogDec((int)n); SerialLogger::Log(b); SerialLogger::Log("\r\n"); }

// the picture the hypervisor draws on has to be the one on the glass
bool screen_ready() {
    uint64_t fb = 0; uint32_t pitch = 0, w = 0, h = 0; uint8_t bpp = 0;
    if (Graphics::ViaVirtio() || !KernelPanic::GetFramebuffer(&fb, &pitch, &w, &h, &bpp) || bpp != 32) return false;
    IntelFlip::YieldScreen();
    return Hyper::Call(HV_CALL_SCREEN, PMM::VirtToPhys(fb), ((uint64_t)w << 32) | h, pitch | (uint64_t)(FramePacer::PanelHz() > 1000 ? 0 : FramePacer::PanelHz()) << 32 | (uint64_t)Hyper::Scale() << 48) == 0;
}

// one question, or the tiles. kurono stands still in here.
uint32_t put(uint64_t* r) {
    uint32_t said = HV_SAID_CANNOT;
    for (uint32_t t = 0; t < 1200; t++) {
        uint64_t x[16];
        for (int i = 0; i < 16; i++) x[i] = r[i];
        HDAudio::Hold(true);
        Hyper::CallAll(x);
        HDAudio::Hold(false);
        if (x[0] == HV_BAD_CALL) return HV_SAID_CANNOT;
        said = (uint32_t)x[0]; g_last_ms = (uint32_t)(x[0] >> 32);
        if (said != HV_SAID_BUSY) break;
        Scheduler::SleepMs(50);             // another one is on the screen
    }
    return said;
}

struct Name { const char* action; uint8_t what; };
// the names of action_table.h that are not simply a settings change
const Name g_names[] = {
    { "terminal command", HV_ASK_COMMAND }, { "agent command", HV_ASK_COMMAND }, { "Debug Mode runs a command", HV_ASK_COMMAND },
    { "system path write", HV_ASK_FILES }, { "raw block device", HV_ASK_DISK }, { "store.make", HV_ASK_DISK }, { "datafs.move", HV_ASK_DISK }, { "diskguard.set", HV_ASK_DISK },
    { "hardware/driver access", HV_ASK_DRIVER }, { "hw.set", HV_ASK_DRIVER }, { "hw.reset", HV_ASK_DRIVER }, { "gfx.start", HV_ASK_DRIVER }, { "gfx.remove", HV_ASK_DRIVER },
    { "kill process", HV_ASK_KILL }, { "change process identity", HV_ASK_USER }, { "mount a partition", HV_ASK_MOUNT },
    { "allow writes to a Linux partition", HV_ASK_LINUX }, { "own.choose", HV_ASK_LINUX }, { "own.discard", HV_ASK_LINUX }, { "linux.own.write", HV_ASK_LINUX }, { "own.rescan", HV_ASK_LINUX }, { "grub.write", HV_ASK_LINUX },
    { "install Kurono OS", HV_ASK_INSTALL }, { "repair the partition table", HV_ASK_REPAIR }, { "run script", HV_ASK_SCRIPT },
    { "user.add", HV_ASK_ACCOUNTS }, { "user.setadmin", HV_ASK_ACCOUNTS }, { "user.passwd", HV_ASK_ACCOUNTS },
    { "pkg.sync", HV_ASK_PROGRAMS }, { "pkg.install", HV_ASK_PROGRAMS }, { "pkg.remove", HV_ASK_PROGRAMS }, { "pkg.update", HV_ASK_PROGRAMS }, { "pkg.updateall", HV_ASK_PROGRAMS },
    { "up.install", HV_ASK_KERNEL }, { "up.back", HV_ASK_KERNEL }, { "up.restart", HV_ASK_KERNEL }, { "bk.backup", HV_ASK_BACKUP }, { "bk.restore", HV_ASK_BACKUP }, { "bk.restart", HV_ASK_BACKUP },
    { "askadmin.set", HV_ASK_NO_MORE }, { "ksa.set", HV_ASK_NO_MORE },
    { "display.apply", HV_ASK_SCREEN }, { "display.resolution", HV_ASK_SCREEN }, { "display.config", HV_ASK_SCREEN }, { "intelmodeset.rate", HV_ASK_SCREEN },
    { "cam.set", HV_ASK_CAMERA }, { "mic.set", HV_ASK_CAMERA }, { "cam.app", HV_ASK_CAMERA }, { "mic.app", HV_ASK_CAMERA },
    { "boot.recovery", HV_ASK_RESTART }, { "kls.start", HV_ASK_PART }, { "kls.stop", HV_ASK_PART },
    { "kmemx.enable", HV_ASK_PART }, { "kmemx.disable", HV_ASK_PART }, { "kmemx.pool", HV_ASK_PART }, { "kmemx.threshold", HV_ASK_PART }, { "amdo", HV_ASK_RIGHTS },
};
}

uint32_t Hyper::Scale() { return (uint32_t)Graphics::GetUIScale(); }
void Hyper::PaintAgain() { Graphics::MarkFullScreenDirty(); Graphics::MarkUIDirty(); }

uint32_t Hyper::WhatIs(const char* action) {
    for (const Name& n : g_names) { int i = 0; while (n.action[i] && action && n.action[i] == action[i]) i++; if (action && !n.action[i] && !action[i]) return n.what; }
    return AdminGate::RuleFor(action) ? HV_ASK_SETTINGS : HV_ASK_OTHER;
}

const char* Hyper::WhyNot() {
    if (!Active()) return nullptr;
    if (!Keyboard::OldOneInUse()) return "The hypervisor cannot see this keyboard, so Kurono asks itself.";
    if (Graphics::ViaVirtio()) return "The hypervisor cannot draw on this screen, so Kurono asks itself.";
    return "Kurono asks itself. This is not the hypervisor.";
}

uint32_t Hyper::Ask(uint32_t what, const char* detail) {
    if (!Active() || !Keyboard::OldOneInUse()) return HV_SAID_CANNOT;
    PushPassword();                         // the newest one, or it would ask for one nobody knows
    if (!screen_ready()) return HV_SAID_CANNOT;
    uint64_t r[16] = {}; uint32_t n = 0;
    while (detail && detail[n] && n < 96) { r[g_order[n / 8]] |= (uint64_t)(uint8_t)detail[n] << (n % 8 * 8); n++; }
    r[0] = HV_CALL_ASK; r[3] = what | n << 8 | (uint32_t)(detail && detail[n] != 0) << 16;
    const uint32_t said = put(r);
    static const char* const word[] = { "?", "allowed", "denied", "nobody answered", "cannot ask", "busy", "refused, too many without a yes", "set", "later", "not possible" };
    SerialLogger::Log("[hyper] asked, "); SerialLogger::Log(word[said < 10 ? said : 0]); say(", kurono stood still for ms ", g_last_ms, "");
    const uint64_t v = Call(HV_CALL_COUNT, HV_COUNT_SPEED);
    say("in 0.1 ms: cpus stopped ", v >> 48, ""); say("in 0.1 ms: first picture ", v & 0xFFFF, ""); say("in 0.1 ms: the whole tile ", v >> 16 & 0xFFFF, ""); say("in 0.1 ms: from the last key to going on ", v >> 32 & 0xFFFF, "");
    KeepClock();
    return said;
}

// the check value of the account that may answer. made and stored where it always was; the
// hypervisor gets a copy, and asks the person when it changes.
void Hyper::PushPassword() {
    if (!Active() || __atomic_exchange_n(&g_one, 1u, __ATOMIC_ACQUIRE)) return;
    static uint8_t s_last[32]; static bool s_have = false;
    uint32_t rounds = 0; char salt[24] = {}; uint8_t d[32];
    const char* who = UserManager::FirstAdminName();
    if (who && UserManager::CheckValue(who, &rounds, salt, d) && !(s_have && KCrypto::Equal(s_last, d, 32))) {
        uint64_t r[16] = {}; uint32_t n = 0;
        while (n < 24 && salt[n]) n++;
        for (uint32_t i = 0; i < 32; i++) r[g_order[i / 8]] |= (uint64_t)d[i] << (i % 8 * 8);
        for (uint32_t i = 0; i < n; i++) r[g_order[4 + i / 8]] |= (uint64_t)(uint8_t)salt[i] << (i % 8 * 8);
        r[0] = HV_CALL_PASSWORD; r[3] = rounds | (uint64_t)n << 32;
        const bool shown = screen_ready();
        const uint32_t said = put(r);
        for (uint32_t i = 0; i < 32; i++) s_last[i] = d[i];
        s_have = true;          // also after a no: it is not asked again and again
        say("the administrator password, 1 = taken: ", said, shown ? "" : ", no screen");
        if (said != HV_SAID_YES) NotificationManager::Post("The old password stays in force", "The hypervisor did not take the new administrator password. Its prompts still want the old one.", NotificationManager::ICON_WARNING, 20000);
    }
    KCrypto::Wipe(d, sizeof(d));
    __atomic_store_n(&g_one, 0u, __ATOMIC_RELEASE);
}

// the three tiles. kurono learns the number alone.
uint32_t Hyper::Setup() {
    if (!Active()) return HV_SAID_FAILED;
    if (!Keyboard::OldOneInUse()) { SerialLogger::Log("[hyper] no tiles: the keyboard in use is one it cannot see\r\n"); return HV_SAID_FAILED; }
    if (!screen_ready()) { say("no tiles: it does not take this screen, hz ", FramePacer::PanelHz(), ""); return HV_SAID_FAILED; }
    uint64_t r[16] = {};
    r[0] = HV_CALL_ASK; r[3] = HV_ASK_SETUP;
    const uint32_t said = put(r);
    const uint64_t wv = Call(HV_CALL_COUNT, HV_COUNT_WATER);
    say("the tiles, 0.01 ms for a picture: ", wv & 0xFFFF, ""); say("pictures a second: ", wv >> 32 & 0xFFFF, "");
    say("the word for the prompts, 7 = set, 8 = later, 9 = not possible: ", said, "");
    PaintAgain();
    KeepClock();
    KeepRecord();
    return said;
}

// the clocks of all cpus stood still together with kurono; the one on the wall did not
void Hyper::KeepClock() {
    static uint64_t s_done = 0;
    if (!Active()) return;
    const uint64_t ms = Call(HV_CALL_COUNT, HV_COUNT_FROZEN);
    const uint64_t s = (ms - __atomic_load_n(&s_done, __ATOMIC_ACQUIRE)) / 1000;
    if (ms == HV_BAD_CALL || ms < s_done || !s) return;
    __atomic_add_fetch(&s_done, s * 1000, __ATOMIC_ACQ_REL);
    TimeManager::StepRealtimeSeconds((int32_t)s);
    Graphics::MarkUIDirty();
}

// the closed record goes to the disk; the loader hands it back at the next start
void Hyper::KeepRecord() {
    if (!Active() || !DiskLog::Ready() || Call(HV_CALL_RECORD, 0) != 1) return;
    uint8_t rec[HV_REC_BYTES];
    for (uint32_t half = 0; half < 2; half++) {
        uint64_t r[16] = {};
        r[0] = HV_CALL_RECORD; r[3] = 2 + half;
        CallAll(r);
        if (r[0] != 1) return;
        for (uint32_t i = 0; i < 96; i++) rec[half * 96 + i] = (uint8_t)(r[g_order[i / 8]] >> (i % 8 * 8));
    }
    const int rc = DiskLog::WriteRootFileReplace("HYPER   REC", rec, sizeof(rec));
    if (!rc) Call(HV_CALL_RECORD, 1);
    say(rc ? "the record could not be written, error " : "the record is on the disk ", (uint64_t)rc, "");
}

void Hyper::Service() { if (!Active()) return; PushPassword(); KeepClock(); KeepRecord(); }
