// this is the workshop helper inside the Kurono under test.
#include "workagent.h"
#include "kos.h"
#include "../virt/work_chan.h"
#include "../ui/uitext.h"
#include "../drivers/graphics.h"
#include "../drivers/keyboard.h"
#include "../drivers/mouse.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../fs/kvfs.h"
#include "../kernel/heap.h"
#include "../kernel/pci.h"
#include "../kernel/pmm.h"
#include "../proc/scheduler.h"
#include "../shell/shell.h"

namespace {
    uint64_t g_phys = 0;
    WorkChan* g_c = nullptr;
    const uint8_t KBD = 62;                       // a keyboard of its own in the report path
    uint8_t g_rep[8];                             // what is held down now
    uint8_t g_btn = 0;
    int g_mx = 0, g_my = 0;

    void wire() {
        uint8_t* b = (uint8_t*)g_c;
        SerialLogger::SetWire((char*)b + WORK_LOG, WORK_LOG_N, &g_c->log_head, &g_c->log_tail);
    }
    void copy(void* d, const void* s, uint32_t n) { uint8_t* a = (uint8_t*)d; const uint8_t* b = (const uint8_t*)s; while (n--) *a++ = *b++; }
    int num(const char*& p) { while (*p == ' ') p++; bool m = *p == '-'; if (m) p++; int v = 0; while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0'); return m ? -v : v; }

    void pointer(int wheel) {
        const int w = Graphics::GetWidth(), h = Graphics::GetHeight();
        if (g_mx < 0) g_mx = 0;
        if (g_my < 0) g_my = 0;
        if (g_mx >= w) g_mx = w - 1;
        if (g_my >= h) g_my = h - 1;
        const int ax = w > 1 ? (int)((int64_t)g_mx * 0x7FFF / (w - 1)) : 0, ay = h > 1 ? (int)((int64_t)g_my * 0x7FFF / (h - 1)) : 0;
        uint8_t r[6] = { g_btn, (uint8_t)ax, (uint8_t)(ax >> 8), (uint8_t)ay, (uint8_t)(ay >> 8), (uint8_t)(int8_t)wheel };
        Mouse::ProcessUSBAbsReport(r, 6);
    }
    void key(int u, bool down) {
        if (u >= 0xE0 && u <= 0xE7) { if (down) g_rep[0] |= (uint8_t)(1 << (u - 0xE0)); else g_rep[0] &= (uint8_t)~(1 << (u - 0xE0)); }
        else {
            int at = -1, room = -1;
            for (int i = 2; i < 8; i++) { if (g_rep[i] == u) at = i; if (!g_rep[i] && room < 0) room = i; }
            if (down && at < 0 && room >= 0) g_rep[room] = (uint8_t)u;
            if (!down && at >= 0) g_rep[at] = 0;
        }
        Keyboard::ProcessUSBReport(KBD, g_rep, 8);
    }

    int events(const char* p) {
        int n = 0;
        while (*p) {
            while (*p == '\n' || *p == ' ') p++;
            const char c = *p;
            if (!c) break;
            p++;
            if (c == 'm') { g_mx = num(p); g_my = num(p); pointer(0); }
            else if (c == 'b') {
                while (*p == ' ') p++;
                const uint8_t bit = *p == 'r' ? 2 : *p == 'm' ? 4 : 1;
                if (*p) p++;
                if (num(p)) g_btn |= bit; else g_btn &= (uint8_t)~bit;
                pointer(0);
            }
            else if (c == 'w') { int k = num(p); while (k) { const int s = k > 0 ? 1 : -1; pointer(s); Scheduler::SleepMs(12); k -= s; } }
            else if (c == 'k') { const int u = num(p); key(u, num(p) != 0); }
            else if (c == 's') Scheduler::SleepMs((uint32_t)num(p));
            else return -1;
            n++;
            while (*p && *p != '\n') p++;
        }
        return n;
    }

    // a script for the linux side, its output and its exit code
    int run(const char* script, uint32_t len, uint32_t secs, char* out, uint32_t max, uint32_t* n) {
        const char* S = "/system/tmp/.kwork.sh"; const char* O = "/system/tmp/.kwork.out"; const char* R = "/system/tmp/.kwork.rc";
        KVFS::Mkdirs("/system/tmp");
        KVFS::WriteFile(S, script, len);
        KVFS::WriteFile(O, "", 0); KVFS::WriteFile(R, "", 0);
        char line[200]; int k = 0;
        const char* a = "busybox timeout "; while (*a) line[k++] = *a++;
        char d[12]; int nd = 0; uint32_t v = secs ? secs : 20; while (v) { d[nd++] = (char)('0' + v % 10); v /= 10; } while (nd) line[k++] = d[--nd];
        a = " sh /tmp/.kwork.wrap"; while (*a) line[k++] = *a++;
        line[k] = 0;
        KVFS::WriteString("/system/tmp/.kwork.wrap", "cd /home/user; export HOME=/home/user USER=user PATH=/usr/bin:/bin\nif [ -x /usr/bin/bash ]; then bash /tmp/.kwork.sh; else sh /tmp/.kwork.sh; fi >/tmp/.kwork.out 2>&1 </dev/null\necho $? >/tmp/.kwork.rc\n");
        static char junk[512];
        KuronoShell::Execute(line, junk, sizeof(junk));
        char rb[16]; int rn = KVFS::ReadFile(R, rb, 15);
        int rc = 124;
        if (rn > 0) { rb[rn] = 0; const char* q = rb; rc = num(q); }
        int sz = KVFS::GetFileSize(O);
        uint32_t off = sz > (int)max ? (uint32_t)sz - max : 0;      // the end is what matters
        int got = sz > 0 ? KVFS::ReadFileAt(O, off, out, max) : 0;
        *n = got > 0 ? (uint32_t)got : 0;
        return rc;
    }

    void answer() {
        static char req[WORK_REQ_N + 1];
        uint8_t* b = (uint8_t*)g_c;
        const uint32_t seq = g_c->req_seq, op = g_c->req_op, arg = g_c->req_arg;
        uint32_t len = g_c->req_len;
        if (len > WORK_REQ_N) len = WORK_REQ_N;
        copy(req, b + WORK_REQ, len); req[len] = 0;
        char* out = (char*)b + WORK_ANS;
        uint32_t n = 0; int rc = 0;
        switch (op) {
            case WORK_PING: break;
            case WORK_SH: {
                char* t = (char*)KernelHeap::Alloc(WORK_ANS_N);
                if (!t) { rc = 1; break; }
                while (len && (req[len - 1] == '\n' || req[len - 1] == ' ')) req[--len] = 0;
                t[0] = 0; KuronoShell::SetExitStatus(0);
                int r = KuronoShell::Execute(req, t, (int)WORK_ANS_N - 1);
                rc = KuronoShell::TakeExitStatus();
                if (r < 0) r = 0;
                if (r > (int)WORK_ANS_N) r = (int)WORK_ANS_N;
                copy(out, t, (uint32_t)r); n = (uint32_t)r;
                KernelHeap::Free(t);
                break;
            }
            case WORK_RUN: {
                char* t = (char*)KernelHeap::Alloc(WORK_ANS_N);
                if (!t) { rc = 1; break; }
                rc = run(req, len, arg, t, WORK_ANS_N, &n);
                copy(out, t, n);
                KernelHeap::Free(t);
                break;
            }
            case WORK_EV: rc = events(req); break;
            case WORK_UI: {
                char* t = (char*)KernelHeap::Alloc(WORK_ANS_N);
                if (!t) { rc = 1; break; }
                n = (uint32_t)UiText::List(t, (int)WORK_ANS_N);
                copy(out, t, n);
                KernelHeap::Free(t);
                break;
            }
            case WORK_PUT: {
                uint32_t k = 0; while (k < len && req[k]) k++;
                if (k >= len) { rc = 2; break; }
                const char* data = req + k + 1; const uint32_t dn = len - k - 1;
                char dir[KVFS_MAX_PATH]; int cut = 0;
                for (int i = 0; req[i] && i < KVFS_MAX_PATH - 1; i++) { dir[i] = req[i]; if (req[i] == '/') cut = i; }
                dir[cut] = 0;
                if (cut) KVFS::Mkdirs(dir);
                rc = arg ? (KVFS::AppendFile(req, data, dn) == KVFS_OK ? 0 : 1) : (KVFS::WriteFile(req, data, dn) == KVFS_OK ? 0 : 1);
                break;
            }
            case WORK_GET: {
                const int sz = KVFS::GetFileSize(req);
                if (sz < 0) { rc = -1; break; }
                char* t = (char*)KernelHeap::Alloc(WORK_ANS_N);
                if (!t) { rc = -1; break; }
                int r = KVFS::ReadFileAt(req, arg, t, WORK_ANS_N);
                n = r > 0 ? (uint32_t)r : 0; copy(out, t, n); rc = sz;
                KernelHeap::Free(t);
                break;
            }
            default: rc = 2;
        }
        g_c->ans_len = n; g_c->ans_rc = rc;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        __atomic_store_n(&g_c->ans_seq, seq, __ATOMIC_RELEASE);
    }

    void entry() {
        SerialLogger::Log("[workagent] this kurono is a test guest, taking requests\r\n");
        uint32_t idle = 0;
        for (;;) {
            if (__atomic_load_n(&g_c->req_seq, __ATOMIC_ACQUIRE) != g_c->ans_seq) { answer(); idle = 0; continue; }
            // sleeps 5 ms while activity is recent and 20 ms when idle.
            Scheduler::SleepMs(idle < 200 ? 5 : 20);
            idle++;
        }
    }
    // the heartbeat is a process of its own: a long request must not look like a hang
    void beat() { for (;;) { g_c->beat = g_c->beat + 1; Scheduler::SleepMs(500); } }
}

void WorkAgent::SetTag(uint64_t addr, uint32_t len, uint32_t version) {
    if (version != WORK_VER || len < WORK_LEN || !addr || addr >= (1ull << 32)) return;
    WorkChan* c = (WorkChan*)(uintptr_t)addr;
    const char* m = "KWCHAN1";
    for (int i = 0; i < 8; i++) if (c->magic[i] != m[i]) return;
    g_phys = addr; g_c = c;
    // the whole machine hangs on bus 0 here, and every look at a pci register costs an exit
    PCI::SetLastBus(0);
    wire();
}
bool WorkAgent::Active() { return g_c != nullptr; }

void WorkAgent::Start() {
    if (!g_c) return;
    g_c = (WorkChan*)PMM::PhysToVirt(g_phys);      // the low addresses belong to programs from here on
    wire();
    UiText::Enable();
    Scheduler::SpawnKernelProcess("workagent", entry, PRIO_NORMAL, 64, 256 * 1024);
    Scheduler::SpawnKernelProcess("workbeat", beat, PRIO_NORMAL, 64, 16 * 1024);
    if (g_c->up < 1) g_c->up = 1;
}
void WorkAgent::DesktopUp() { if (g_c) g_c->up = 2; }

// end of file.
