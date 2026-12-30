// guestctl: see guestctl.h.
#include "guestctl.h"
#include "vm_host.h"
#include "../drivers/serial.h"
#include "../userprogs/embedded_userprogs.h"
#include "../fs/kvfs.h"
#include "../drivers/timer.h"
#include "../proc/scheduler.h"

namespace {

// the guest side of `vm xrun`. Prepare looks for the version mark "xrun v2", so bump it when this
// changes and old guests get the new one. v2 also writes a .kx-<id>.rc file last. The kernel can then
// start the helper detached and wait on the drop box, instead of holding the agent's one exec slot for
// the whole command. A stuck git clone would otherwise block every other kguest call.
const char kXrun[] =
    "#!/bin/sh\n"
    "# xrun v2: run a script from the kurono vmshare, put its output back there, then .rc (satoru)\n"
    "id=$1\n"
    "K=/usr/local/bin/kxfer\n"
    "d=/tmp/kx; mkdir -p $d || exit 125\n"
    "done_rc() { echo $1 > $d/$id.rc; $K put $d/$id.rc .kx-$id.rc >/dev/null 2>&1; rm -f $d/$id.rc; }\n"
    "$K get .kx-$id.sh $d/$id.sh >/dev/null 2>&1 || { echo \"xrun: .kx-$id.sh is not in vmshare\"; echo \"xrun: .kx-$id.sh is not in vmshare\" > $d/$id.e; $K put $d/$id.e .kx-$id.e >/dev/null 2>&1; done_rc 125; exit 125; }\n"
    "sh -l $d/$id.sh </dev/null >$d/$id.o 2>$d/$id.e\n"
    "rc=$?\n"
    "$K put $d/$id.o .kx-$id.o >/dev/null 2>&1 || echo \"xrun: could not return stdout\" | tee -a $d/$id.e\n"
    "$K put $d/$id.e .kx-$id.e >/dev/null 2>&1 || echo \"xrun: could not return stderr\"\n"
    "done_rc $rc\n"
    "rm -f $d/$id.sh $d/$id.o $d/$id.e\n"
    "exit $rc\n";

// my linux keeps kurono's guest tools in /run/kurono (a tmpfs the guest's
// initramfs made): nothing of kurono is ever written to the user's own system,
// whatever the disk mode
bool own_guest() { VMHost::Info vi; VMHost::GetInfo(&vi); return vi.distro == VMHost::DISTRO_OWN; }
const char* kx_bin() { return own_guest() ? "/run/kurono/kxfer" : "/usr/local/bin/kxfer"; }
const char* kx_xrun() { return own_guest() ? "/run/kurono/xrun" : "/usr/local/lib/kurono/xrun"; }
char g_xrun_text[2048];
const char* xrun_text(uint32_t* len) {
    // kXrun with K= pointing at this guest's kxfer
    const char* k = "K=/usr/local/bin/kxfer\n";
    int kl = 0; while (k[kl]) kl++;
    int o = 0;
    for (int i = 0; kXrun[i] && o < (int)sizeof(g_xrun_text) - 64; ) {
        bool m = true; for (int j = 0; j < kl; j++) if (kXrun[i + j] != k[j]) { m = false; break; }
        if (m) { const char* r = "K="; while (*r) g_xrun_text[o++] = *r++; for (const char* b = kx_bin(); *b; ) g_xrun_text[o++] = *b++; g_xrun_text[o++] = '\n'; i += kl; }
        else g_xrun_text[o++] = kXrun[i++];
    }
    g_xrun_text[o] = 0;
    if (own_guest()) {   // its scratch dir in the tmpfs too
        const char* t = "d=/tmp/kx;";
        for (int i = 0; g_xrun_text[i]; i++) {
            bool m = true; for (int j = 0; t[j]; j++) if (g_xrun_text[i + j] != t[j]) { m = false; break; }
            if (!m) continue;
            const char* r = "d=/run/kurono/kx;";
            int rl = 0; while (r[rl]) rl++;
            int tl = 10, n = o;
            if (n + rl - tl >= (int)sizeof(g_xrun_text) - 1) break;
            for (int k = n; k >= i + tl; k--) g_xrun_text[k + rl - tl] = g_xrun_text[k];
            for (int k = 0; k < rl; k++) g_xrun_text[i + k] = r[k];
            o = n + rl - tl;
            break;
        }
    }
    *len = (uint32_t)o;
    return g_xrun_text;
}

bool g_xrun_sync = false;   // kurono.xrunsync=1: the old blocking xrun (one command at a time)

uint32_t g_ready_gen = 0;   // VMHost::Generation() the tools were checked in

const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
char g_cmd[4300];
char g_out[2048];

void put(char* m, int cap, const char* s) {
    int n = 0; while (m[n]) n++;
    while (s && *s && n < cap - 1) m[n++] = *s++;
    m[n] = 0;
}

int gexec(const char* cmd, uint32_t secs) {
    int rc = -1;
    int n = VMHost::Exec(cmd, g_out, sizeof(g_out), secs * 1000u, &rc);
    if (n < 0) return -1000;
    return rc;
}

// a kernel buffer into a guest file: base64 in ~3.9 KB pieces, then decode,
// chmod and an atomic rename
bool push_bytes(const uint8_t* data, uint32_t len, const char* guest_path, const char* mode) {
    // the staging file: the tmpfs on my linux (its /tmp may be on the user's disk)
    const char* stg = own_guest() ? "/run/kurono/kx/.kx.b64" : "/tmp/.kx.b64";
    {
        int p = 0; auto add = [&](const char* s) { while (*s && p < (int)sizeof(g_cmd) - 1) g_cmd[p++] = *s++; };
        add("rm -f "); add(stg); g_cmd[p] = 0;
        if (gexec(g_cmd, 30) != 0) return false;
    }
    uint32_t i = 0;
    while (i < len) {
        int p = 0;
        const char* a = "printf %s '";
        while (*a) g_cmd[p++] = *a++;
        int chunk = 0;
        while (i < len && chunk < 3900) {
            uint32_t v = (uint32_t)data[i] << 16;
            int have = 1;
            if (i + 1 < len) { v |= (uint32_t)data[i + 1] << 8; have++; }
            if (i + 2 < len) { v |= data[i + 2]; have++; }
            g_cmd[p++] = B64[(v >> 18) & 63];
            g_cmd[p++] = B64[(v >> 12) & 63];
            g_cmd[p++] = have > 1 ? B64[(v >> 6) & 63] : '=';
            g_cmd[p++] = have > 2 ? B64[v & 63] : '=';
            i += 3; chunk += 4;
        }
        const char* z = "' >> ";
        while (*z) g_cmd[p++] = *z++;
        for (const char* q = stg; *q; q++) g_cmd[p++] = *q;
        g_cmd[p] = 0;
        if (gexec(g_cmd, 30) != 0) return false;
    }
    int p = 0;
    auto add = [&](const char* s) { while (*s && p < (int)sizeof(g_cmd) - 1) g_cmd[p++] = *s++; };
    add("base64 -d "); add(stg); add(" > "); add(guest_path); add(".new && chmod "); add(mode); add(" ");
    add(guest_path); add(".new && mv -f "); add(guest_path); add(".new "); add(guest_path); add(" && rm -f "); add(stg);
    g_cmd[p] = 0;
    return gexec(g_cmd, 30) == 0;
}

}  // namespace

namespace GuestCtl {

bool Prepare(char* msg, int cap) {
    msg[0] = 0;
    if (!VMHost::AgentReady()) { put(msg, cap, "no guest running (kguest start, then kguest wait)"); return false; }
    if (g_ready_gen && g_ready_gen == VMHost::Generation()) return true;
    char chk[200]; chk[0] = 0;
    put(chk, sizeof(chk), "test -x "); put(chk, sizeof(chk), kx_bin()); put(chk, sizeof(chk), " && grep -q 'xrun v2' ");
    put(chk, sizeof(chk), kx_xrun()); put(chk, sizeof(chk), " 2>/dev/null");
    int rc = gexec(chk, 60);
    if (rc == 0) { g_ready_gen = VMHost::Generation(); return true; }
    if (rc == -1000) { put(msg, cap, "the guest agent did not answer"); return false; }
    if (!EmbeddedUserprogs::HasKxfer()) { put(msg, cap, "this kernel has no kxfer blob (build tools/selfhost/kxfer.c)"); return false; }
    SerialLogger::Log("[guestctl] laying kxfer + xrun into the guest\r\n");
    uint32_t xl = 0;
    const char* xt = xrun_text(&xl);
    // the guest's own stty at agent start can run before the tty is open, and opening it can undo
    // the setting. Without raw and no echo every input line is echoed back in 16 byte pieces.
    // That is slow next to the hypervisor and makes a 4 kb line time out.
    gexec("stty -F /dev/hvc1 raw -echo 2>/dev/null", 30);
    if (gexec(own_guest() ? "mkdir -p /run/kurono" : "mkdir -p /usr/local/bin /usr/local/lib/kurono", 30) != 0 ||
        !push_bytes(EmbeddedUserprogs::KxferData(), EmbeddedUserprogs::KxferSize(), kx_bin(), "755") ||
        !push_bytes((const uint8_t*)xt, xl, kx_xrun(), "755")) {
        put(msg, cap, "copying kxfer/xrun into the guest failed");
        SerialLogger::Log("[guestctl] push failed\r\n");
        return false;
    }
    // the hypercall answers only inside a kurono guest: prove it end to end
    char ls[96]; ls[0] = 0; put(ls, sizeof(ls), kx_bin()); put(ls, sizeof(ls), " ls >/dev/null");
    if (gexec(ls, 30) != 0) { put(msg, cap, "kxfer cannot reach vmshare (v9fs hypercall)"); return false; }
    g_ready_gen = VMHost::Generation();
    SerialLogger::Log("[guestctl] guest tools ready\r\n");
    put(msg, cap, own_guest() ? "guest tools ready (/run/kurono/kxfer, /run/kurono/xrun)" : "guest tools installed (/usr/local/bin/kxfer, /usr/local/lib/kurono/xrun)");
    return true;
}

void SetSyncXrun(bool on) { g_xrun_sync = on; }

int Run(const char* id, uint32_t timeout_s, char* msg, int cap) {
    msg[0] = 0;
    for (int i = 0; id[i]; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') || i > 40) {
            put(msg, cap, "bad id"); return 2;
        }
    }
    if (!Prepare(msg, cap)) return 125;
    msg[0] = 0;
    if (timeout_s < 1) timeout_s = 1;
    if (timeout_s > 86400) timeout_s = 86400;
    if (!g_xrun_sync) {
        // run detached. The agent only starts xrun, which takes milliseconds, and is free again. The
        // command is done when its .kx-<id>.rc file arrives in the drop box. So any number of kguest
        // calls can run at once, and a stuck one blocks nothing.
        char rcpath[96]; int q = 0;
        auto addp = [&](const char* s) { while (*s && q < (int)sizeof(rcpath) - 1) rcpath[q++] = *s++; };
        addp("/home/user/vmshare/.kx-"); addp(id); addp(".rc"); rcpath[q] = 0;
        if (KVFS::Exists(rcpath)) KVFS::Unlink(rcpath);
        // a local line: several xruns can be in here at once now, g_cmd is shared
        char lc[128]; int lp = 0;
        auto addl = [&](const char* s) { while (*s && lp < (int)sizeof(lc) - 1) lc[lp++] = *s++; };
        addl("nohup sh "); addl(kx_xrun()); addl(" "); addl(id); addl(" </dev/null >/dev/null 2>&1 &");
        lc[lp] = 0;
        int lrc = gexec(lc, 30);
        if (lrc == -1000) {
            bool up = VMHost::AgentReady();
            put(msg, cap, up ? "the guest agent did not take the command" : "the guest stopped or its agent went away");
            return 125;
        }
        uint64_t t0 = Timer::GetRealMs64();
        for (;;) {
            char b[16]; int n = KVFS::Exists(rcpath) ? KVFS::ReadFile(rcpath, b, sizeof(b) - 1) : 0;
            if (n > 0) {
                b[n] = 0;
                bool nl = false; int v = 0;
                for (int i = 0; i < n; i++) { if (b[i] == '\n') nl = true; else if (b[i] >= '0' && b[i] <= '9') v = v * 10 + (b[i] - '0'); }
                if (nl) { KVFS::Unlink(rcpath); return v & 0xFF; }   // the newline marks a complete write
            }
            if (!VMHost::AgentReady()) { put(msg, cap, "the guest stopped or its agent went away"); return 125; }
            if (Timer::GetRealMs64() - t0 > (uint64_t)timeout_s * 1000u) {
                put(msg, cap, "timed out (the command keeps running in the guest; other kguest calls are not blocked)");
                return 124;
            }
            Scheduler::SleepMs(50);
        }
    }
    int p = 0;
    auto add = [&](const char* s) { while (*s && p < (int)sizeof(g_cmd) - 1) g_cmd[p++] = *s++; };
    add("sh "); add(kx_xrun()); add(" "); add(id);
    g_cmd[p] = 0;
    int rc = -1;
    int n = VMHost::Exec(g_cmd, g_out, sizeof(g_out), timeout_s * 1000u, &rc);
    if (n < 0) {
        bool up = VMHost::AgentReady();
        put(msg, cap, up ? "timed out (the command keeps running in the guest)" : "the guest stopped or its agent went away");
        return up ? 124 : 125;
    }
    // xrun's own messages. The stock agent always sends one empty output line, so only a line
    // with text in it counts.
    bool text = false;
    for (int i = 0; i < n; i++) if (g_out[i] > ' ') { text = true; break; }
    if (text) put(msg, cap, g_out);
    if (rc < 0) rc = 1;
    return rc & 0xFF;
}

}  // namespace GuestCtl

// end of file.
