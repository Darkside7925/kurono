#include "linux_cmds.h"
#include "../net/ipv6.h"
#include "../fs/pathbuf.h"
#include "../virt/vm_host.h"
#include "../virt/workguest.h"
#include "../virt/vi8042.h"   // vm type / vm key
#include "../virt/kloop.h"    // vm kloop
#include "../virt/guestctl.h"   // vm xprep / xrun for kguest
#include "../virt/ownlinux.h"   // vm mylinux
#include "../apps/alpine_term.h"
#include "../apps/settings_linux.h"   // vm term new: foot windows from the guest
#include "../fs/kvfs.h"
#include "../linux/gpu_prime.h"   // prime-run
#include "../fs/vfs_walk.h"   // mount-aware walks/grep for the caller migration
#include "../fs/mount_table.h" // df reports every mount from the table
#include "../kernel/time.h"
#include "../drivers/timer.h"
#include "../kernel/heap.h"
#include "../proc/scheduler.h"
#include "../drivers/hwinfo.h"       // the pci scan for lspci and lsmod
#include "../drivers/audio_server.h"
#include "../kernel/pmm.h"           // physical view for smbios
#include "../linux/kls.h"            // hostname for uname
#include "../proc/smp.h"       // per-cpu busy ticks for top
#include "../hal/hal.h"        // per-pid cpu time for ps/top
#include "../kernel/memacct.h" // resident pages for ps/top
#include "../drivers/serial.h"
#include "../drivers/audio.h"
#include "../drivers/cpu_detect.h"
#include "../drivers/e1000.h"
#include "../drivers/gpu_probe.h"
#include "../drivers/nvidia_gpu.h"
#include "../drivers/intel_gpu.h"
#include "../drivers/amd_gpu.h"
#include "../drivers/bga.h"
#include "../drivers/graphics.h"
#include "../drivers/nvme.h"
#include "../drivers/blockdev.h"  // real disk list for lsblk/blkid
#include "../linux/ext4.h"        // mount ext4 partitions by name
#include "../security/admin.h"    // read approvals end with the mount
#include "../system/klkl_client.h"   // other systems' volumes on /mnt
#include "../drivers/usb.h"
#include "../drivers/hda.h"
#include "../drivers/virtio_gpu.h"
#include "../drivers/display_mgr.h"
#include "../net/network.h"
#include "../net/tcpip.h"
#include "../fs/fat32.h"           // live fat32 mount (mount/fls/fcat)
#include "../system/installer.h"   // partition scan for mount fat32 nvme
#include "../system/logging.h"
#include "../linux/linux_syscall.h"
#include "../linux/linux_drivers.h"
#include "../virt/hypervisor.h"
#include "../virt/vmm.h"
#include "../virt/alpine_data.h"
#include "../virt/debian_data.h"
#include "../linux/gl_support.h"   // glsetup/glrun software-gl harness
#include "../kernel/kld_auto.h"
#include "../kernel/kld_supervisor.h"   // kld reload
#include "../drivers/disklog.h"   // root files for kld reload
#include "../drivers/timer.h"
#include "../proc/scheduler.h"

//  linux bridge - posix-like commands for kurono shell

static int _pad(char* out, int p, int mx, int from, int width);
static int _slen(const char* s) { int n=0; while (s[n]) n++; return n; }
static void _scpy(char* d, const char* s, int m) {
    int i=0; while (s[i] && i<m-1) { d[i]=s[i]; i++; } d[i]=0;
}
static bool _seq(const char* a, const char* b) {
    while (*a && *b) { if (*a!=*b) return false; a++; b++; } return *a==*b;
}
static int _sa(char* b, int p, int m, const char* s) {
    while (*s && p<m-1) b[p++]=*s++;  b[p]=0; return p;
}
static int _sac(char* b, int p, int m, char c) { if (p<m-1) {b[p++]=c; b[p]=0;} return p; }
static int _sai(char* b, int p, int m, int v) {
    if (v<0) { p=_sac(b,p,m,'-'); v=-v; }
    if (v==0) return _sac(b,p,m,'0');
    char t[12]; int ti=0;
    while (v>0) { t[ti++]='0'+(v%10); v/=10; }
    while (ti>0) p=_sac(b,p,m,t[--ti]);
    return p;
}
static int _sau(char* b, int p, int m, unsigned int v) {
    if (v==0) return _sac(b,p,m,'0');
    char t[12]; int ti=0;
    while (v>0) { t[ti++]='0'+(v%10); v/=10; }
    while (ti>0) p=_sac(b,p,m,t[--ti]);
    return p;
}

static void _log_runtime_event(const char* component, const char* action, const char* detail) {
    char line[256];
    int p = 0;
    line[0] = 0;
    p = _sa(line, p, sizeof(line), action ? action : "event");
    if (detail && *detail) {
        p = _sa(line, p, sizeof(line), ": ");
        p = _sa(line, p, sizeof(line), detail);
    }
    RuntimeLog::LogSystem(component ? component : "system", line);
}

static int _atoi(const char* s) {
    int v=0; bool neg=false;
    if (*s=='-') { neg=true; s++; }
    while (*s>='0' && *s<='9') { v=v*10+(*s-'0'); s++; }
    return neg ? -v : v;
}

static int _sah(char* b, int p, int m, unsigned int v, int digits=4) {
    static const char hex[] = "0123456789abcdef";
    char t[9]; int ti = 0;
    if (v == 0) { for (int i = 0; i < digits; i++) t[ti++] = '0'; }
    else { while (v > 0) { t[ti++] = hex[v & 0xF]; v >>= 4; } }
    while (ti < digits) t[ti++] = '0';
    while (ti > 0) p = _sac(b, p, m, t[--ti]);
    return p;
}

static int _sa64(char* b, int p, int m, uint64_t v) {
    if (v == 0) return _sac(b, p, m, '0');
    char t[21]; int ti = 0;
    while (v > 0) { t[ti++] = '0' + (int)(v % 10); v /= 10; }
    while (ti > 0) p = _sac(b, p, m, t[--ti]);
    return p;
}
static bool _starts_with(const char* s, const char* prefix) {
    if (!s || !prefix) return false;
    int i = 0;
    while (prefix[i]) { if (s[i] != prefix[i]) return false; i++; }
    return true;
}
static LinuxDriver* _find_bound_driver_by_prefixes(const char* const* prefixes, int count) {
    LinuxDriver* drivers = LinuxDriverFramework::GetDrivers();
    int driver_count = LinuxDriverFramework::GetDriverCount();
    for (int i = 0; i < driver_count; i++) {
        if (!(drivers[i].bound || drivers[i].state == LDRV_ACTIVE)) continue;
        for (int p = 0; p < count; p++) {
            if (_starts_with(drivers[i].name, prefixes[p])) return &drivers[i];
        }
    }
    return nullptr;
}
static LinuxDriver* _find_wifi_driver() {
    static const char* prefixes[] = {
        "wifi_", "iwl", "ath", "rtw", "rtl", "brcm", "mt76", "cfg80211", "mac80211"
    };
    return _find_bound_driver_by_prefixes(prefixes, (int)(sizeof(prefixes) / sizeof(prefixes[0])));
}
static LinuxDriver* _find_bt_driver() {
    static const char* prefixes[] = {
        "bluetooth_", "bluetooth", "bt", "hci"
    };
    return _find_bound_driver_by_prefixes(prefixes, (int)(sizeof(prefixes) / sizeof(prefixes[0])));
}
static bool _guest_tools_enabled() {
    // settings > linux "use linux" off disables the guest commands too
    return Hypervisor::IsLinuxGuestEnabled() && VMHost::Enabled();
}
static bool _guest_is_alpine() {
    return Hypervisor::GetLinuxGuestProfile() == LINUX_GUEST_ALPINE;
}
static bool _guest_is_debian() {
    return Hypervisor::GetLinuxGuestProfile() == LINUX_GUEST_DEBIAN;
}

static const int LINUX_HTTP_BUFFER_MAX = 512 * 1024;

static int _http_find_header_end(const char* data, int len) {
    for (int i = 0; i + 3 < len; i++) {
        if (data[i] == '\r' && data[i + 1] == '\n' &&
            data[i + 2] == '\r' && data[i + 3] == '\n') {
            return i + 4;
        }
    }
    return -1;
}

static int _http_hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool _http_contains_ci(const char* haystack, const char* needle) {
    int hl = _slen(haystack);
    int nl = _slen(needle);
    if (nl == 0 || hl < nl) return false;
    for (int i = 0; i <= hl - nl; i++) {
        bool match = true;
        for (int j = 0; j < nl; j++) {
            char a = haystack[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a = (char)(a + ('a' - 'A'));
            if (b >= 'A' && b <= 'Z') b = (char)(b + ('a' - 'A'));
            if (a != b) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

// *whole: the closing 0 chunk was seen and nothing was clipped
static int _http_decode_chunked(const char* src, int src_len, char* dst, int dst_max, bool* whole) {
    *whole = true;
    bool clipped = false;
    int sp = 0;
    int dp = 0;
    while (sp < src_len) {
        while (sp < src_len && (src[sp] == '\r' || src[sp] == '\n')) sp++;
        if (sp >= src_len) break;

        int chunk_size = 0;
        bool saw_digit = false;
        while (sp < src_len) {
            if (src[sp] == ';') {
                while (sp < src_len && !(src[sp] == '\r' && sp + 1 < src_len && src[sp + 1] == '\n')) sp++;
                break;
            }
            if (src[sp] == '\r' && sp + 1 < src_len && src[sp + 1] == '\n') {
                sp += 2;
                break;
            }
            int hv = _http_hex(src[sp]);
            if (hv < 0) return -1;
            chunk_size = (chunk_size << 4) | hv;
            saw_digit = true;
            sp++;
        }
        if (!saw_digit) return -1;
        if (chunk_size == 0) { *whole = !clipped; return dp; }
        if (sp + chunk_size > src_len) return -1;

        int copy = chunk_size;
        if (dp + copy > dst_max - 1) { copy = dst_max - 1 - dp; clipped = true; }
        for (int i = 0; i < copy; i++) dst[dp + i] = src[sp + i];
        dp += copy;
        sp += chunk_size;

        if (sp + 1 < src_len && src[sp] == '\r' && src[sp + 1] == '\n') sp += 2;
    }
    *whole = false;
    return dp;
}

// Content-Length from the header block, -1 when the server sent none
static long long _http_content_length(const char* headers, int len) {
    static const char* key = "\ncontent-length:";
    for (int i = 0; i < len; i++) {
        int k = 0;
        while (key[k] && i + k < len) {
            char c = headers[i + k];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            if (c != key[k]) break;
            k++;
        }
        if (key[k]) continue;
        int j = i + k;
        while (j < len && headers[j] == ' ') j++;
        long long v = 0;
        if (j >= len || headers[j] < '0' || headers[j] > '9') return -1;
        while (j < len && headers[j] >= '0' && headers[j] <= '9' && v < (1ll << 50)) v = v * 10 + (headers[j++] - '0');
        return v;
    }
    return -1;
}

static bool _parse_http_url(const char* url, char* host, int host_max,
                            char* path, int path_max, uint16_t* port,
                            bool* https) {
    if (!url || !host || host_max < 2 || !path || path_max < 2 || !port || !https) return false;

    host[0] = 0;
    path[0] = '/';
    path[1] = 0;
    *port = 80;
    *https = false;

    const char* cursor = url;
    if (_starts_with(cursor, "http://")) {
        cursor += 7;
    } else if (_starts_with(cursor, "https://")) {
        cursor += 8;
        *https = true;
        *port = 443;
    }

    int hp = 0;
    while (*cursor && *cursor != '/' && *cursor != ':' && hp < host_max - 1) {
        host[hp++] = *cursor++;
    }
    host[hp] = 0;
    if (hp == 0) return false;

    if (*cursor == ':') {
        cursor++;
        int parsed_port = 0;
        while (*cursor >= '0' && *cursor <= '9') {
            parsed_port = parsed_port * 10 + (*cursor - '0');
            cursor++;
        }
        if (parsed_port > 0 && parsed_port <= 65535) *port = (uint16_t)parsed_port;
    }

    if (*cursor == 0) return true;

    int pp = 0;
    while (*cursor && pp < path_max - 1) path[pp++] = *cursor++;
    path[pp] = 0;
    return path[0] == '/';
}

static void _filename_from_url_path(const char* path, char* out, int out_max) {
    if (!out || out_max < 2) return;

    const char* leaf = path;
    for (const char* p = path; p && *p; p++) {
        if (*p == '/') leaf = p + 1;
    }
    if (!leaf || !*leaf) {
        _scpy(out, "index.html", out_max);
        return;
    }

    int i = 0;
    while (leaf[i] && leaf[i] != '?' && leaf[i] != '#' && i < out_max - 1) {
        out[i] = leaf[i];
        i++;
    }
    out[i] = 0;
    if (i == 0) _scpy(out, "index.html", out_max);
}

static bool _http_get_plain(const char* url, char* body_out, int body_max,
                            int* status_out, int* body_len_out,
                            char* err_out, int err_max, bool* cut_out) {
    if (cut_out) *cut_out = false;
    if (err_out && err_max > 0) err_out[0] = 0;
    if (body_out && body_max > 0) body_out[0] = 0;
    if (!url || !body_out || body_max < 2) {
        if (err_out) _scpy(err_out, "invalid HTTP request buffer", err_max);
        return false;
    }
    if (!TCPStack::IsUp()) {
        if (err_out) _scpy(err_out, "TCP/IP stack is unavailable on this boot", err_max);
        return false;
    }

    char host[128];
    char path[256];
    uint16_t port = 80;
    bool https = false;
    if (!_parse_http_url(url, host, sizeof(host), path, sizeof(path), &port, &https)) {
        if (err_out) _scpy(err_out, "unsupported URL format", err_max);
        return false;
    }
    if (https) {
        if (err_out) _scpy(err_out, "HTTPS is not supported yet; use plain http:// URLs", err_max);
        return false;
    }

    RuntimeLog::LogAppEvent("terminal", "http-get", url);

    IPv4Address ip_addr;
    if (!Network::Resolve(host, &ip_addr)) {
        _log_runtime_event("http", "resolve failed", host);
        if (err_out) _scpy(err_out, "hostname resolution failed", err_max);
        return false;
    }
    uint32_t ip = TCPStack::MakeIP(ip_addr.bytes[0], ip_addr.bytes[1], ip_addr.bytes[2], ip_addr.bytes[3]);

    int sock = TCPStack::Socket(SOCK_STREAM);
    if (sock < 0) {
        _log_runtime_event("http", "socket unavailable", host);
        if (err_out) _scpy(err_out, "no free TCP sockets are available", err_max);
        return false;
    }

    char* response = (char*)KernelHeap::Alloc(LINUX_HTTP_BUFFER_MAX + 1);
    if (!response) {
        TCPStack::Close(sock);
        if (err_out) _scpy(err_out, "not enough heap for HTTP response buffer", err_max);
        return false;
    }

    bool ok = false;
    do {
        if (!TCPStack::Connect(sock, ip, port)) {
            _log_runtime_event("http", "connect failed", host);
            if (err_out) _scpy(err_out, "TCP connect failed", err_max);
            break;
        }

        char request[512];
        int rp = 0;
        rp = _sa(request, rp, sizeof(request), "GET ");
        rp = _sa(request, rp, sizeof(request), path);
        rp = _sa(request, rp, sizeof(request), " HTTP/1.1\r\nHost: ");
        rp = _sa(request, rp, sizeof(request), host);
        rp = _sa(request, rp, sizeof(request), "\r\nUser-Agent: KuronoShell/1.0\r\nConnection: close\r\nAccept: */*\r\n\r\n");

        if (TCPStack::Send(sock, request, rp) != rp) {
            _log_runtime_event("http", "request send failed", host);
            if (err_out) _scpy(err_out, "HTTP request send failed", err_max);
            break;
        }

        int total = 0;
        bool gave_up = false;   // idle timeout or ctrl+c, not the peer closing
        // this waits on wall-clock time, receiving until the peer closes or 10 seconds
        // pass; an iteration count can give up before a network reply arrives.
        uint32_t last_rx_ms = Timer::GetTicks();
        const uint32_t http_idle_timeout_ms = 10000u;
        while (total < LINUX_HTTP_BUFFER_MAX) {
            if (KuronoShell::IsCommandCancelRequested()) { gave_up = true; break; }
            TCPStack::Tick();
            int got = TCPStack::Recv(sock, response + total, LINUX_HTTP_BUFFER_MAX - total);
            if (got < 0) {
                _log_runtime_event("http", "response receive failed", host);
                if (err_out) _scpy(err_out, "HTTP response receive failed", err_max);
                total = -1;
                break;
            }
            if (got == 0) {
                if (TCPStack::IsPeerClosed(sock)) {
                    break;
                }
                if ((uint32_t)(Timer::GetTicks() - last_rx_ms) >= http_idle_timeout_ms) {
                    gave_up = true;
                    break;
                }
                KuronoShell::PumpUI();
                Scheduler::SleepMs(1);
                continue;
            }
            total += got;
            last_rx_ms = Timer::GetTicks();
        }

        if (total <= 0) {
            _log_runtime_event("http", "no response data", host);
            if (err_out && err_out[0] == 0) _scpy(err_out, "remote host returned no data", err_max);
            break;
        }

        response[total] = 0;
        int header_end = _http_find_header_end(response, total);
        if (header_end < 0) {
            _log_runtime_event("http", "invalid response headers", host);
            if (err_out) _scpy(err_out, "HTTP headers terminator not found", err_max);
            break;
        }

        int status = 0;
        const char* status_ptr = response;
        while (*status_ptr && *status_ptr != ' ') status_ptr++;
        if (*status_ptr == ' ') status = _atoi(status_ptr + 1);
        if (status_out) *status_out = status;

        char status_line[128];
        int sp = 0;
        status_line[0] = 0;
        sp = _sa(status_line, sp, sizeof(status_line), host);
        sp = _sa(status_line, sp, sizeof(status_line), " status ");
        sp = _sai(status_line, sp, sizeof(status_line), status);
        _log_runtime_event("http", "response", status_line);

        int body_len = total - header_end;
        bool cut = false;
        const long long clen = _http_content_length(response, header_end);
        const char first_body = response[header_end];
        response[header_end] = 0;   // look for the header in the headers only
        const bool chunked = _http_contains_ci(response, "Transfer-Encoding: chunked");
        response[header_end] = first_body;
        if (chunked) {
            bool whole = false;
            body_len = _http_decode_chunked(response + header_end, total - header_end, body_out, body_max, &whole);
            if (body_len < 0) {
                _log_runtime_event("http", "chunk decode failed", host);
                if (err_out) _scpy(err_out, "chunked HTTP body is cut off or malformed", err_max);
                break;
            }
            cut = !whole;
        } else {
            if (body_len > body_max - 1) { body_len = body_max - 1; cut = true; }
            for (int i = 0; i < body_len; i++) body_out[i] = response[header_end + i];
            if (clen >= 0) cut = cut || (long long)body_len < clen;
            else cut = cut || gave_up || total >= LINUX_HTTP_BUFFER_MAX;
        }
        if (cut_out) *cut_out = cut;

        body_out[body_len] = 0;
        if (body_len_out) *body_len_out = body_len;
        ok = true;
    } while (false);

    TCPStack::Close(sock);
    KernelHeap::Free(response);
    return ok;
}

static int _append_vm_state_name(char* out, int p, int mx, VMState st) {
    switch (st) {
        case VM_STATE_UNINITIALIZED: return _sa(out, p, mx, "UNINITIALIZED");
        case VM_STATE_CREATED:       return _sa(out, p, mx, "CREATED");
        case VM_STATE_RUNNING:       return _sa(out, p, mx, "RUNNING");
        case VM_STATE_PAUSED:        return _sa(out, p, mx, "PAUSED");
        case VM_STATE_HALTED:        return _sa(out, p, mx, "HALTED");
        case VM_STATE_CRASHED:       return _sa(out, p, mx, "CRASHED");
        case VM_STATE_REBOOTING:     return _sa(out, p, mx, "REBOOTING");
        case VM_STATE_DESTROYED:     return _sa(out, p, mx, "DESTROYED");
        default:                     return _sa(out, p, mx, "UNKNOWN");
    }
}

static int _append_alpine_boot_diagnostics(char* out, int p, int mx) {
    const VMStats& st = Hypervisor::GetStats();
    int loglen = Hypervisor::GetAlpineBootLogLen();
    VMState vmst = Hypervisor::GetState();

    p = _sa(out, p, mx, "Diagnostics:\n");
    p = _sa(out, p, mx, "  HW virtualization: ");
    p = _sa(out, p, mx, Hypervisor::IsAvailable() ? "available" : "unavailable");
    p = _sac(out, p, mx, '\n');

    p = _sa(out, p, mx, "  Backend: ");
    if (VMM::IsWHPX()) p = _sa(out, p, mx, "WHPX");
    else if (VMM::GetType() == VIRT_INTEL_VTX) p = _sa(out, p, mx, "Intel VT-x");
    else if (VMM::GetType() == VIRT_AMD_SVM) p = _sa(out, p, mx, "AMD-V");
    else p = _sa(out, p, mx, "none");
    if (VMM::IsNested()) p = _sa(out, p, mx, " (nested)");
    p = _sac(out, p, mx, '\n');

    if (VMM::IsWHPX()) {
        p = _sa(out, p, mx, "  WHPX nested virtualization: ");
        p = _sa(out, p, mx, VMM::IsWHPXNestedOk() ? "supported" : "blocked by host");
        p = _sac(out, p, mx, '\n');
    }

    p = _sa(out, p, mx, "  VM state: ");
    p = _append_vm_state_name(out, p, mx, vmst);
    p = _sac(out, p, mx, '\n');

    p = _sa(out, p, mx, "  Boot log bytes: ");
    p = _sai(out, p, mx, loglen);
    p = _sac(out, p, mx, '\n');

    p = _sa(out, p, mx, "  VM exits: ");
    p = _sau(out, p, mx, st.total_exits);
    p = _sa(out, p, mx, ", serial tx: ");
    p = _sau(out, p, mx, st.serial_bytes_tx);
    p = _sa(out, p, mx, ", serial rx: ");
    p = _sau(out, p, mx, st.serial_bytes_rx);
    p = _sac(out, p, mx, '\n');

    p = _sa(out, p, mx, "  Alpine payloads: kernel ");
    p = _sau(out, p, mx, (unsigned int)(alpine_kernel_size() / 1024));
    p = _sa(out, p, mx, " KB, initramfs ");
    p = _sau(out, p, mx, (unsigned int)(alpine_initramfs_size() / 1024));
    p = _sa(out, p, mx, " KB\n");

    if (!Hypervisor::IsAvailable()) {
        p = _sa(out, p, mx, "  Cause: hardware virtualization is unavailable to the guest hypervisor.\n");
        if (VMM::IsWHPX() && !VMM::IsWHPXNestedOk()) {
            p = _sa(out, p, mx, "  Cause detail: WHPX/Hyper-V is active but nested VT-x/AMD-V is not exposed to Kurono.\n");
            p = _sa(out, p, mx, "  Fix: run under KVM on Linux, disable Hyper-V/WHPX for this test, or boot on bare metal.\n");
        } else {
            p = _sa(out, p, mx, "  Fix: enable Intel VT-x or AMD-V in firmware, then boot Kurono outside a host that masks nested virtualization.\n");
        }
    } else if (vmst == VM_STATE_CRASHED && loglen == 0) {
        p = _sa(out, p, mx, "  Cause: the VM failed before Alpine produced serial output.\n");
        if (VMM::IsWHPX()) {
            p = _sa(out, p, mx, "  Likely reason: WHPX allowed guest launch but blocked nested VM entry.\n");
        }
    } else if ((vmst == VM_STATE_RUNNING || vmst == VM_STATE_PAUSED) && loglen == 0) {
        p = _sa(out, p, mx, "  Cause: Alpine stayed alive but did not reach ttyS0 output inside the exit budget.\n");
        p = _sa(out, p, mx, "  Try again with a larger exit budget, for example: vm boot-alpine 500000\n");
    } else if (loglen > 0) {
        p = _sa(out, p, mx, "  Serial reached Kurono. Review the boot log above for the last kernel line.\n");
    }

    return p;
}

static bool lc_arg_is_decimal_pos(const char* s) {
    if (!s || !s[0]) return false;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return false;
    }
    return true;
}

// a failed command: the message, and a status for kcmd and $? style callers
static int lc_fail(char* out, int mx, const char* cmd, const char* what, const char* why) {
    KuronoShell::SetExitStatus(1);
    int p = _sa(out, 0, mx, cmd);
    p = _sa(out, p, mx, ": ");
    if (what) { p = _sac(out, p, mx, '\''); p = _sa(out, p, mx, what); p = _sa(out, p, mx, "': "); }
    p = _sa(out, p, mx, why);
    return _sac(out, p, mx, '\n');
}

static const char* lc_kvfs_why(int err) {
    switch (err) {
        case KVFS_ERR_NOT_FOUND: return "no such file or directory";
        case KVFS_ERR_EXISTS:    return "file exists";
        case KVFS_ERR_NOT_DIR:   return "not a directory";
        case KVFS_ERR_IS_DIR:    return "is a directory";
        case KVFS_ERR_FULL:      return "no space left";
        case KVFS_ERR_PERM:      return "permission denied";
        case KVFS_ERR_NO_MEM:    return "out of memory";
        case KVFS_ERR_NOT_EMPTY: return "directory not empty";
        case KVFS_ERR_INVALID:   return "invalid argument";
        default:                 return "failed";
    }
}

// the text a filter works on: the named file, or the piped input when there is
// no operand or it is "-".
struct LcText {
    const char* data = "";
    int  len = 0;
    char* owned = nullptr;
    bool cut = false;
    ~LcText() { if (owned) KernelHeap::Free(owned); }
};
static const int LC_FILTER_MAX = 1024 * 1024;

// returns false with *why set when there is nothing to read
static bool lc_text_open(const char* file, LcText* t, const char** why) {
    if (!file || _seq(file, "-")) {
        int n = 0;
        const char* d = KuronoShell::PipeInput(&n);
        if (!d) { *why = "no file given and nothing piped in"; return false; }
        t->data = d;
        t->len = n;
        return true;
    }
    KVFSStatInfo si;
    if (KVFS::StatInfo(file, &si, false) != KVFS_OK) { *why = "no such file or directory"; return false; }
    if (si.type == KVFS_DIR || si.type == KVFS_MOUNTPOINT) { *why = "is a directory"; return false; }
    // generated files report size 0, so never ask for less than one chunk
    uint64_t want = si.size > (uint64_t)KVFS_MAX_CONTENT ? (uint64_t)si.size : (uint64_t)KVFS_MAX_CONTENT;
    if (want > (uint64_t)LC_FILTER_MAX) want = LC_FILTER_MAX;
    t->owned = (char*)KernelHeap::Alloc((uint32_t)want + 1);
    if (!t->owned) { *why = "out of memory"; return false; }
    int n = KVFS::ReadFile(file, t->owned, (uint32_t)want);
    if (n < 0) { *why = "cannot read file"; return false; }
    t->owned[n] = 0;
    t->data = t->owned;
    t->len = n;
    t->cut = (uint64_t)si.size > want;
    return true;
}

static int lc_copy(char* out, int p, int mx, const char* s, int n) {
    for (int i = 0; i < n && p < mx - 1; i++) out[p++] = s[i];
    if (mx > 0) out[p < mx ? p : mx - 1] = 0;
    return p;
}

static int lc_note_cut(char* out, int p, int mx, const char* cmd, const LcText& t) {
    if (!t.cut) return p;
    p = _sa(out, p, mx, cmd);
    return _sa(out, p, mx, ": file too big, only the first 1 MB was read\n");
}

// next line of a buffer: false at the end. *n excludes the newline
static bool lc_line(const char* d, int len, int* pos, const char** line, int* n) {
    if (*pos >= len) return false;
    int s = *pos, e = s;
    while (e < len && d[e] != '\n') e++;
    *line = d + s;
    *n = e - s;
    *pos = e + 1;
    return true;
}

static char lc_lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

void LinuxCmds::RegisterAll(KuronoShell* sh) {
    using namespace LinuxCmds;

    // these register as env_linux so the shell conflict system triggers
    // when the same name exists in env_windows (dir/ls, del/rm, etc.)
    sh->RegisterCommand("ls",       "List directory (Linux)",  ENV_LINUX, "filesystem", cmd_ls);
    sh->RegisterCommand("mkdir",    "Create directory",        ENV_LINUX, "filesystem", cmd_mkdir);
    sh->RegisterCommand("rmdir",    "Remove directory",        ENV_LINUX, "filesystem", cmd_rmdir);
    sh->RegisterCommand("rm",       "Remove file",             ENV_LINUX, "filesystem", cmd_rm);
    sh->RegisterCommand("cp",       "Copy file",               ENV_LINUX, "filesystem", cmd_cp);
    sh->RegisterCommand("mv",       "Move/rename file",        ENV_LINUX, "filesystem", cmd_mv);
    sh->RegisterCommand("cat",      "Display file contents",   ENV_LINUX, "filesystem", cmd_cat);
    sh->RegisterCommand("grep",     "Search text in files",    ENV_LINUX, "text",       cmd_grep);
    sh->RegisterCommand("ps",       "List processes",          ENV_LINUX, "system",     cmd_ps);
    sh->RegisterCommand("kill",     "Kill process",            ENV_LINUX, "system",     cmd_kill);
    sh->RegisterCommand("ifconfig", "Network interfaces",      ENV_LINUX, "network",    cmd_ifconfig);
    sh->RegisterCommand("hostname", "Show hostname",           ENV_LINUX, "system",     cmd_hostname);
    sh->RegisterCommand("pwd",      "Print working directory", ENV_LINUX, "filesystem", cmd_pwd);
    sh->RegisterCommand("uname",    "System name",             ENV_LINUX, "system",     cmd_uname);
    sh->RegisterCommand("uptime",   "System uptime",           ENV_LINUX, "system",     cmd_uptime);
    sh->RegisterCommand("whoami",   "Current user",            ENV_LINUX, "system",     cmd_whoami);
    sh->RegisterCommand("date",     "Show date/time",          ENV_LINUX, "system",     cmd_date);

    sh->RegisterCommand("cd",       "Change directory",        ENV_AUTO, "filesystem", cmd_cd);
    sh->RegisterCommand("touch",    "Create empty file",       ENV_AUTO, "filesystem", cmd_touch);
    sh->RegisterCommand("head",     "Show first N lines",      ENV_AUTO, "text",       cmd_head);
    sh->RegisterCommand("tail",     "Show last N lines",       ENV_AUTO, "text",       cmd_tail);
    sh->RegisterCommand("wc",       "Word/line/char count",    ENV_AUTO, "text",       cmd_wc);
    sh->RegisterCommand("chmod",    "Change permissions",      ENV_AUTO, "filesystem", cmd_chmod);
    sh->RegisterCommand("stat",     "File status",             ENV_AUTO, "filesystem", cmd_stat);
    sh->RegisterCommand("df",       "Disk free space",         ENV_AUTO, "filesystem", cmd_df);
    sh->RegisterCommand("du",       "Disk usage",              ENV_AUTO, "filesystem", cmd_du);
    sh->RegisterCommand("ln",       "Create link",             ENV_AUTO, "filesystem", cmd_ln);
    sh->RegisterCommand("find",     "Search files",            ENV_AUTO, "filesystem", cmd_find);
    sh->RegisterCommand("which",    "Locate a command",        ENV_AUTO, "system",     cmd_which);
    sh->RegisterCommand("tee",      "Tee output to file",      ENV_AUTO, "text",       cmd_tee);
    sh->RegisterCommand("sort",     "Sort lines",              ENV_AUTO, "text",       cmd_sort);
    sh->RegisterCommand("uniq",     "Unique lines",            ENV_AUTO, "text",       cmd_uniq);
    sh->RegisterCommand("tr",       "Translate chars",         ENV_AUTO, "text",       cmd_tr);
    sh->RegisterCommand("free",     "Memory usage",            ENV_AUTO, "system",     cmd_free);
    sh->RegisterCommand("mount",    "Show mounts / mount [-t ext4|fat32] <part|dev> [start_lba]", ENV_AUTO, "system", cmd_mount);
    sh->RegisterCommand("umount",   "Unmount a mounted ext4 or fat32 volume", ENV_AUTO, "system", cmd_umount);
    sh->RegisterCommand("fls",      "List a mounted fat32 directory",       ENV_AUTO, "filesystem", cmd_fls);
    sh->RegisterCommand("fcat",     "Dump a file from the fat32 volume",    ENV_AUTO, "filesystem", cmd_fcat);
    sh->RegisterCommand("els",      "List a mounted ext4 directory",        ENV_AUTO, "filesystem", cmd_els);
    sh->RegisterCommand("ecat",     "Dump a file from the ext4 volume",     ENV_AUTO, "filesystem", cmd_ecat);
    sh->RegisterCommand("dmesg",    "Serial log tail (/kurono/var/log/serial.log)", ENV_AUTO, "system", cmd_dmesg);
    sh->RegisterCommand("journal",  "KVFS log tail viewer",                     ENV_AUTO, "system", cmd_journal);
    sh->RegisterCommand("lspci",    "List PCI devices",        ENV_AUTO, "system",     cmd_lspci);
    sh->RegisterCommand("lsmod",    "List loaded drivers",     ENV_AUTO, "system",     cmd_lsmod);
    sh->RegisterCommand("drivers",  "Driver status summary",   ENV_AUTO, "system",     cmd_drivers);
    sh->RegisterCommand("lsblk",    "List block devices",      ENV_AUTO, "system",     cmd_lsblk);
    sh->RegisterCommand("blkid",    "Identify partitions",     ENV_AUTO, "system",     cmd_blkid);
    sh->RegisterCommand("lsusb",    "List USB devices",        ENV_AUTO, "system",     cmd_lsusb);
    sh->RegisterCommand("lscpu",    "CPU architecture info",   ENV_AUTO, "system",     cmd_lscpu);
    sh->RegisterCommand("modprobe", "Load kernel module",      ENV_AUTO, "system",     cmd_modprobe);
    sh->RegisterCommand("modinfo",  "Module information",      ENV_AUTO, "system",     cmd_modinfo);
    sh->RegisterCommand("insmod",   "Insert kernel module",    ENV_AUTO, "system",     cmd_insmod);
    sh->RegisterCommand("rmmod",    "Remove kernel module",    ENV_AUTO, "system",     cmd_rmmod);
    sh->RegisterCommand("dmidecode","DMI/SMBIOS info",         ENV_AUTO, "system",     cmd_dmidecode);
    sh->RegisterCommand("hwinfo",   "Hardware information",    ENV_AUTO, "system",     cmd_hwinfo);
    sh->RegisterCommand("top",      "Process/CPU monitor",     ENV_AUTO, "system",     cmd_top);
    sh->RegisterCommand("ip",       "IP routing/address",      ENV_AUTO, "network",    cmd_ip);
    sh->RegisterCommand("ss",       "Socket statistics",       ENV_AUTO, "network",    cmd_ss);
    sh->RegisterCommand("ping",     "Ping host",               ENV_AUTO, "network",    cmd_ping);
    sh->RegisterCommand("wget",     "Download URL",            ENV_AUTO, "network",    cmd_wget);
    sh->RegisterCommand("curl",     "Transfer data",           ENV_AUTO, "network",    cmd_curl);

    // linux syscall execution - runs real linux programs via syscall layer
    sh->RegisterCommand("linux-exec", "Run program via Linux syscalls", ENV_AUTO, "linux", cmd_linux_exec);
    sh->RegisterCommand("syscall",    "Direct Linux syscall test",      ENV_AUTO, "linux", cmd_syscall);

    // hypervisor / vm management - create, boot, run linux guest vms
    sh->RegisterCommand("vm",         "Manage virtual machines",        ENV_AUTO, "virt",  cmd_vm);
    sh->RegisterCommand("kld",        "KLD driver containers (reload)", ENV_AUTO, "virt",  cmd_kld);

    // debian guest (alpine and apk are in shell.cpp)
    sh->RegisterCommand("debian",     "Debian Linux guest VM",          ENV_AUTO, "system", cmd_debian);
    sh->RegisterCommand("apt",        "Debian package manager",         ENV_AUTO, "package", cmd_apt);
    sh->RegisterCommand("glsetup",    "Install software GL from GLTAR.TAR", ENV_AUTO, "linux", GlSupport::CmdSetup);
    sh->RegisterCommand("glrun",      "Run a native EGL/GLES program",       ENV_AUTO, "linux", GlSupport::CmdRun);
    sh->RegisterCommand("prime-run",  "Start an app on the nvidia gpu",      ENV_AUTO, "linux", GpuPrime::Cmd);
}

//  filesystem commands

int LinuxCmds::cmd_ls(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    const char* path = (argc > 1) ? argv[1] : ".";
    bool long_fmt = false;
    bool show_all = false;

    // parse flags
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            for (int j = 1; argv[i][j]; j++) {
                if (argv[i][j] == 'l') long_fmt = true;
                if (argv[i][j] == 'a') show_all = true;
            }
        } else {
            path = argv[i];
        }
    }

    // StatInfo and ListNode go through the mount table, so this listing works for a KVFS path
    // and for a directory on a mounted volume alike. On a miss they run the plain KVFS code unchanged.
    KVFSStatInfo dst;
    if (KVFS::StatInfo(path, &dst, false) != KVFS_OK)
        return _sa(out, 0, mx, "ls: cannot access: No such directory\n");
    if (dst.type != KVFS_DIR && dst.type != KVFS_MOUNTPOINT)
        return _sa(out, 0, mx, "ls: cannot access: No such directory\n");

    int p = 0;
    if (long_fmt) {
        // total counts the entries through ListNode, so a mounted directory reports its real count.
        int total = 0, start = 0;
        for (;;) {
            KVFSEntry ce[4];
            int next = 0;
            int got = KVFS::ListNode(path, start, ce, 4, &next, nullptr, nullptr);
            if (got <= 0) break;
            total += got;
            if (next <= start) break;
            start = next;
        }
        p = _sa(out, p, mx, "total ");
        p = _sai(out, p, mx, total);
        p = _sac(out, p, mx, '\n');
    }

    int start = 0;
    for (;;) {
        KVFSEntry ent[4];
        int next = 0;
        int got = KVFS::ListNode(path, start, ent, 4, &next, nullptr, nullptr);
        if (got <= 0) break;
        for (int i = 0; i < got; i++) {
            const char* name = ent[i].name;
            uint32_t type = ent[i].type;
            bool is_dir = (type == KVFS_DIR || type == KVFS_MOUNTPOINT);
            if (!show_all && name[0] == '.') continue;

            if (long_fmt) {
                KVFSStatInfo cs;
                PathBuf cpath;
                VfsWalk::JoinPath(cpath, KVFS_MAX_PATH, path, name);
                bool have = (KVFS::StatInfo(cpath, &cs, true) == KVFS_OK);
                uint32_t ctype = have ? cs.type : type;
                bool cdir = (ctype == KVFS_DIR || ctype == KVFS_MOUNTPOINT);
                // type
                p = _sac(out, p, mx, cdir ? 'd' : (ctype == KVFS_SYMLINK ? 'l' : '-'));
                // permissions
                unsigned short m = have ? (unsigned short)(cs.mode & 07777) : 0;
                p = _sac(out, p, mx, (m & 0400) ? 'r' : '-');
                p = _sac(out, p, mx, (m & 0200) ? 'w' : '-');
                p = _sac(out, p, mx, (m & 0100) ? 'x' : '-');
                p = _sac(out, p, mx, (m & 040) ? 'r' : '-');
                p = _sac(out, p, mx, (m & 020) ? 'w' : '-');
                p = _sac(out, p, mx, (m & 010) ? 'x' : '-');
                p = _sac(out, p, mx, (m & 04) ? 'r' : '-');
                p = _sac(out, p, mx, (m & 02) ? 'w' : '-');
                p = _sac(out, p, mx, (m & 01) ? 'x' : '-');
                // size
                unsigned int sz = have ? (unsigned int)cs.size : 0;
                p = _sa(out, p, mx, "  ");
                p = _sau(out, p, mx, sz);
                // pad
                int sl = 1; unsigned int tmp = sz;
                while (tmp >= 10) { sl++; tmp /= 10; }
                for (int j = sl; j < 8; j++) p = _sac(out, p, mx, ' ');
                p = _sac(out, p, mx, ' ');
            }

            // name with color indicator
            if (is_dir) {
                p = _sa(out, p, mx, name);
                p = _sac(out, p, mx, '/');
            } else if (type == KVFS_SYMLINK) {
                p = _sa(out, p, mx, name);
                if (long_fmt) {
                    PathBuf lpath;
                    VfsWalk::JoinPath(lpath, KVFS_MAX_PATH, path, name);
                    p = _sa(out, p, mx, " -> ");
                    KVFSStatInfo ls;
                    if (KVFS::StatInfo(lpath, &ls, true) == KVFS_OK && ls.LinkTarget()[0]) {
                        p = _sa(out, p, mx, ls.LinkTarget());
                    } else if (KVFSNode* ln = KVFS::ResolveNoFollow(lpath)) {
                        // KVFS keeps the target of an `ln -s` link in content, and this prints it.
                        if (ln->content) p = _sa(out, p, mx, (const char*)ln->content);
                    }
                }
            } else {
                p = _sa(out, p, mx, name);
            }
            // one name per line into a pipe, as ls does
            p = _sac(out, p, mx, (long_fmt || KuronoShell::PipedOutput()) ? '\n' : '\t');
        }
        if (next <= start) break;
        start = next;
    }
    if (!long_fmt && !KuronoShell::PipedOutput()) p = _sac(out, p, mx, '\n');
    return p;
}

int LinuxCmds::cmd_cd(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    const char* path = (argc > 1) ? argv[1] : nullptr;
    if (!path) {
        const char* home = sh->GetVar("HOME");
        path = home ? home : "/";
    }
    if (_seq(path, "-")) {
        const char* old = sh->GetVar("OLDPWD");
        if (old) path = old;
        else return _sa(out, 0, mx, "cd: OLDPWD not set\n");
    }

    // save old
    char old_cwd[256];
    _scpy(old_cwd, KVFS::GetCwd(), 256);

    if (!KVFS::IsDir(path)) return _sa(out, 0, mx, "cd: No such directory\n");

    KVFS::SetCwd(path);
    sh->SetVar("OLDPWD", old_cwd);
    sh->SetVar("PWD", KVFS::GetCwd());
    return 0;
}

int LinuxCmds::cmd_pwd(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    int p = _sa(out, 0, mx, KVFS::GetCwd());
    return _sac(out, p, mx, '\n');
}

int LinuxCmds::cmd_mkdir(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _sa(out, 0, mx, "Usage: mkdir [-p] <dir>\n");
    bool parents = false;
    for (int i = 1; i < argc; i++) {
        if (_seq(argv[i], "-p")) { parents = true; continue; }
        int err = parents ? KVFS::Mkdirs(argv[i]) : KVFS::Mkdir(argv[i]);
        if (err != KVFS_OK) {
            int p = _sa(out, 0, mx, "mkdir: cannot create '");
            p = _sa(out, p, mx, argv[i]);
            return _sa(out, p, mx, "'\n");
        }
    }
    return 0;
}

int LinuxCmds::cmd_rmdir(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _sa(out, 0, mx, "Usage: rmdir <dir>\n");
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') continue;
        int err = KVFS::Rmdir(argv[i]);
        if (err != KVFS_OK) {
            int p = _sa(out, 0, mx, "rmdir: failed '");
            p = _sa(out, p, mx, argv[i]);
            return _sa(out, p, mx, "'\n");
        }
    }
    return 0;
}

int LinuxCmds::cmd_rm(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _sa(out, 0, mx, "Usage: rm [-rf] <file...>\n");
    bool recursive = false, force = false;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            for (int j = 1; argv[i][j]; j++) {
                if (argv[i][j] == 'r' || argv[i][j] == 'R') recursive = true;
                if (argv[i][j] == 'f') force = true;
            }
        }
    }
    int p = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') continue;
        KVFSStatInfo si;
        if (KVFS::StatInfo(argv[i], &si, true) != KVFS_OK) {
            if (!force) p += lc_fail(out + p, mx - p, "rm", argv[i], "no such file or directory");
            continue;
        }
        // StatInfo is forwarded through the mount table; Rmdir/Unlink too.  A
        // mounted directory that still holds entries fails Rmdir exactly like a
        // non-empty KVFS one (rm has no recursive delete here today).
        int err;
        if (si.type == KVFS_DIR || si.type == KVFS_MOUNTPOINT) {
            if (!recursive) {
                p += lc_fail(out + p, mx - p, "rm", argv[i], "is a directory (use -r)");
                continue;
            }
            err = KVFS::Rmdir(argv[i]);
        } else {
            err = KVFS::Unlink(argv[i]);
        }
        if (err != KVFS_OK) p += lc_fail(out + p, mx - p, "rm", argv[i], lc_kvfs_why(err));
    }
    return p;
}

extern bool ls_boot_flag(const char* token);

// a volume mounted by hand is a pool volume of its own, read-only. it is not the
// legacy Ext4 facade, which the linux layer takes for every path kvfs does not
// have: one `mount -t ext4` of the installed linux made /home, /tmp and the rest
// go to that disk (mkdir: read-only file system). kurono.shellmount=legacy is the
// old mount.
static Ext4Vol* g_shell_vol = nullptr;
static bool lc_shell_legacy() { return ls_boot_flag("kurono.shellmount=legacy"); }
static Ext4Vol* lc_e4_vol() {
    if (g_shell_vol) return g_shell_vol;
    return Ext4::IsMounted() ? Ext4::Legacy() : nullptr;
}
// -1: not on the volume either
static int lc_cp_from_vol(const char* src, const char* dst, char* out, int mx) {
    Ext4Inode in;
    if (src[0] != '/' || g_shell_vol->Stat(src, &in) != 0) return -1;
    if ((in.i_mode & EXT4_S_IFMT) != EXT4_S_IFREG) return lc_fail(out, mx, "cp", src, "not a regular file");
    const uint64_t sz = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
    if (sz > (64u << 20)) return lc_fail(out, mx, "cp", src, "larger than 64 MB");
    PathBuf to;
    if (!to.ok()) return lc_fail(out, mx, "cp", dst, "out of memory");
    int n = 0;
    while (dst[n] && n < to.cap - 1) { to[n] = dst[n]; n++; }
    if (KVFS::IsDir(dst)) {
        const char* base = src;
        for (const char* c = src; *c; c++) if (*c == '/') base = c + 1;
        if (n && to[n - 1] != '/' && n < to.cap - 1) to[n++] = '/';
        while (*base && n < to.cap - 1) to[n++] = *base++;
    }
    to[n] = 0;
    uint8_t* buf = (uint8_t*)KernelHeap::Alloc((size_t)sz + 1);
    if (!buf) return lc_fail(out, mx, "cp", src, "out of memory");
    const int got = sz ? g_shell_vol->ReadWholeFile(src, buf, (uint32_t)sz) : 0;
    int err = KVFS_OK;
    if ((uint64_t)got == sz) err = KVFS::WriteFile(to, buf, (uint32_t)sz);
    KernelHeap::Free(buf);
    if ((uint64_t)got != sz) return lc_fail(out, mx, "cp", src, "read error");
    if (err < 0) return lc_fail(out, mx, "cp", to, lc_kvfs_why(err));
    return 0;
}

int LinuxCmds::cmd_cp(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 3) return _sa(out, 0, mx, "Usage: cp <src> <dst>\n");
    // a source kurono does not have, on the volume mounted by hand
    if (g_shell_vol && !KVFS::Exists(argv[1])) {
        const int r = lc_cp_from_vol(argv[1], argv[2], out, mx);
        if (r >= 0) return r;
    }
    int err = KVFS::Copy(argv[1], argv[2]);
    if (err != KVFS_OK) return lc_fail(out, mx, "cp", argv[1], lc_kvfs_why(err));
    return 0;
}

int LinuxCmds::cmd_mv(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 3) return _sa(out, 0, mx, "Usage: mv <src> <dst>\n");
    int err = KVFS::Move(argv[1], argv[2]);
    if (err != KVFS_OK) return lc_fail(out, mx, "mv", argv[1], lc_kvfs_why(err));
    return 0;
}

int LinuxCmds::cmd_touch(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _sa(out, 0, mx, "Usage: touch <file...>\n");
    int p = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') continue;
        // Exists/CreateFile forward through the mount table: touch works on a
        // file under /home and creates it on the volume when absent.
        if (KVFS::Exists(argv[i])) {
            // there is no call to set file times
            p = _sa(out, p, mx, "touch: '");
            p = _sa(out, p, mx, argv[i]);
            p = _sa(out, p, mx, "' exists, its time was not updated\n");
            continue;
        }
        int err = KVFS::CreateFile(argv[i]);
        if (err != KVFS_OK) p += lc_fail(out + p, mx - p, "touch", argv[i], lc_kvfs_why(err));
    }
    return p;
}

int LinuxCmds::cmd_cat(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    int p = 0, files = 0;
    for (int i = 1; i <= argc; i++) {
        const char* f = nullptr;
        if (i < argc) {
            if (argv[i][0] == '-' && argv[i][1]) continue;
            f = argv[i];
            files++;
        } else if (files) break;
        LcText t; const char* why = "";
        if (!lc_text_open(f, &t, &why)) {
            if (!f) return _sa(out, 0, mx, "Usage: cat <file...>\n");
            p += lc_fail(out + p, mx - p, "cat", f, why);
            continue;
        }
        p = lc_copy(out, p, mx, t.data, t.len);
        p = lc_note_cut(out, p, mx, "cat", t);
    }
    return p;
}

// head and tail share the option forms: -n N, -nN, -N
static bool lc_count_opts(int argc, const char** argv, int* lines, const char** file) {
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (a[0] != '-' || !a[1]) { *file = a; continue; }
        const char* num = a + 1;
        if (*num == 'n') {
            num++;
            if (!*num) { if (++i >= argc) return false; num = argv[i]; }
        }
        if (!lc_arg_is_decimal_pos(num)) return false;
        *lines = _atoi(num);
    }
    return true;
}

int LinuxCmds::cmd_head(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    int lines = 10;
    const char* file = nullptr;
    if (!lc_count_opts(argc, argv, &lines, &file)) return _sa(out, 0, mx, "Usage: head [-n N] [file]\n");
    LcText t; const char* why = "";
    if (!lc_text_open(file, &t, &why)) return lc_fail(out, mx, "head", file, why);

    int p = 0, lc = 0;
    for (int i = 0; i < t.len && lc < lines && p < mx - 1; i++) {
        out[p++] = t.data[i];
        if (t.data[i] == '\n') lc++;
    }
    out[p] = 0;
    return p;
}

int LinuxCmds::cmd_tail(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    int lines = 10;
    const char* file = nullptr;
    if (!lc_count_opts(argc, argv, &lines, &file)) return _sa(out, 0, mx, "Usage: tail [-n N] [file]\n");
    LcText t; const char* why = "";
    if (!lc_text_open(file, &t, &why)) return lc_fail(out, mx, "tail", file, why);
    if (t.cut) return lc_fail(out, mx, "tail", file, "file bigger than 1 MB, its end was not read");
    if (lines <= 0) return 0;

    // the newline that ends the last line does not start another one
    int end = t.len;
    if (end > 0 && t.data[end - 1] == '\n') end--;
    int lc = 0, start = 0;
    for (int i = end - 1; i >= 0; i--) {
        if (t.data[i] == '\n' && ++lc == lines) { start = i + 1; break; }
    }
    return lc_copy(out, 0, mx, t.data + start, t.len - start);
}

int LinuxCmds::cmd_wc(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    bool fl = false, fw = false, fc = false;
    const char* file = nullptr;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (a[0] != '-' || !a[1]) { file = a; continue; }
        for (int j = 1; a[j]; j++) {
            if (a[j] == 'l') fl = true;
            else if (a[j] == 'w') fw = true;
            else if (a[j] == 'c') fc = true;
            else return _sa(out, 0, mx, "Usage: wc [-lwc] [file]\n");
        }
    }
    LcText t; const char* why = "";
    if (!lc_text_open(file, &t, &why)) return lc_fail(out, mx, "wc", file, why);
    if (t.cut) return lc_fail(out, mx, "wc", file, "file bigger than 1 MB, not counted");

    int lines = 0, words = 0;
    bool in_word = false;
    for (int i = 0; i < t.len; i++) {
        char c = t.data[i];
        if (c == '\n') lines++;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') in_word = false;
        else if (!in_word) { in_word = true; words++; }
    }

    int p = 0;
    if (!fl && !fw && !fc) fl = fw = fc = true;
    const bool one = (fl + fw + fc) == 1;
    if (fl) { if (!one) p = _sa(out, p, mx, "  "); p = _sai(out, p, mx, lines); }
    if (fw) { if (!one) p = _sa(out, p, mx, "  "); p = _sai(out, p, mx, words); }
    if (fc) { if (!one) p = _sa(out, p, mx, "  "); p = _sai(out, p, mx, t.len); }
    if (file) { p = _sac(out, p, mx, ' '); p = _sa(out, p, mx, file); }
    return _sac(out, p, mx, '\n');
}

int LinuxCmds::cmd_chmod(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 3) return _sa(out, 0, mx, "Usage: chmod <mode> <file>\n");
    // parse octal mode
    unsigned short mode = 0;
    for (int i = 0; argv[1][i]; i++) {
        if (argv[1][i] >= '0' && argv[1][i] <= '7')
            mode = mode * 8 + (argv[1][i] - '0');
    }
    int err = KVFS::Chmod(argv[2], mode);
    if (err != KVFS_OK) return _sa(out, 0, mx, "chmod: failed\n");
    return 0;
}

int LinuxCmds::cmd_stat(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _sa(out, 0, mx, "Usage: stat <file>\n");
    KVFSStatInfo st;
    if (KVFS::StatInfo(argv[1], &st, false) != KVFS_OK)
        return _sa(out, 0, mx, "stat: cannot stat: No such file\n");

    int p = 0;
    p = _sa(out, p, mx, "  File: ");
    p = _sa(out, p, mx, VfsWalk::BaseName(argv[1]));
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "  Size: ");
    p = _sau(out, p, mx, (unsigned int)st.size);
    p = _sa(out, p, mx, "  Type: ");
    p = _sa(out, p, mx, (st.type == KVFS_DIR || st.type == KVFS_MOUNTPOINT) ? "directory"
                          : (st.type == KVFS_SYMLINK ? "symlink" : "regular file"));
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "  Mode: 0");
    // octal
    unsigned short m = (unsigned short)(st.mode & 07777);
    p = _sac(out, p, mx, '0' + ((m >> 6) & 7));
    p = _sac(out, p, mx, '0' + ((m >> 3) & 7));
    p = _sac(out, p, mx, '0' + (m & 7));
    p = _sa(out, p, mx, "  Uid: ");
    p = _sau(out, p, mx, st.uid);
    p = _sa(out, p, mx, "  Gid: ");
    p = _sau(out, p, mx, st.gid);
    p = _sac(out, p, mx, '\n');
    return p;
}

static int df_u64(char* b, int p, int m, unsigned long long v) {
    if (v == 0) return _sac(b, p, m, '0');
    char t[24]; int ti = 0;
    while (v > 0) { t[ti++] = (char)('0' + (int)(v % 10)); v /= 10; }
    while (ti > 0) p = _sac(b, p, m, t[--ti]);
    return p;
}
static int df_name(char* b, int p, int m, const char* name) {
    p = _sa(b, p, m, name);
    int len = 0; while (name[len]) len++;
    for (int i = len; i < 15 && p < m - 1; i++) p = _sac(b, p, m, ' ');
    return p;
}
struct DfCtx { char* out; int p; int mx; };
static int df_line(DfCtx* c, const char* name, const char* mount,
                   uint64_t ktotal, uint64_t kused, uint64_t kavail) {
    int p = df_name(c->out, c->p, c->mx, name);
    p = _sa(c->out, p, c->mx, " ");
    p = df_u64(c->out, p, c->mx, ktotal);
    p = _sa(c->out, p, c->mx, "  ");
    p = df_u64(c->out, p, c->mx, kused);
    p = _sa(c->out, p, c->mx, "  ");
    p = df_u64(c->out, p, c->mx, kavail);
    p = _sa(c->out, p, c->mx, "  ");
    int pct = ktotal ? (int)(kused * 100 / ktotal) : 0;
    p = _sai(c->out, p, c->mx, pct);
    p = _sac(c->out, p, c->mx, '%');
    p = _sa(c->out, p, c->mx, "   ");
    p = _sa(c->out, p, c->mx, mount);
    p = _sac(c->out, p, c->mx, '\n');
    c->p = p;
    return p;
}
// one line per mount-table entry, with the volume's StatFs.
static void df_mount_cb(const char* path, Ext4Vol* v, uint8_t flags, void* arg) {
    (void)v; (void)flags;
    DfCtx* c = (DfCtx*)arg;
    KMountHit h; char rest[256];
    if (!MountTable::Lookup(path, &h, rest, sizeof(rest))) return;
    uint64_t blocks = 0, bfree = 0, files = 0, ffree = 0; uint32_t bs = 0;
    MountTable::VolStatFs(h, &blocks, &bfree, &files, &ffree, &bs);
    MountTable::Unpin(h);
    if (bs == 0) bs = 4096;
    uint64_t per_k = bs / 1024 ? bs / 1024 : 1;
    uint64_t ktot = blocks * per_k;
    uint64_t kfree = bfree * per_k;
    uint64_t kused = blocks >= bfree ? (blocks - bfree) * per_k : 0;
    df_line(c, path, path, ktot, kused, kfree);
}

int LinuxCmds::cmd_df(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    int p = 0;
    p = _sa(out, p, mx, "Filesystem     1K-blocks  Used Available Use% Mounted on\n");

    // every mounted data volume, from the mount table.
    DfCtx c{out, p, mx};
    MountTable::ForEach(df_mount_cb, &c);
    p = c.p;

    // the fat32 volume, only when one is mounted
    if (FAT32::IsMounted()) {
        uint64_t total = 0, freeb = 0;
        FAT32::StatFs(&total, &freeb);
        uint64_t ktot = total / 1024, kfree = freeb / 1024;
        uint64_t kused = ktot >= kfree ? ktot - kfree : 0;
        c.p = p;
        p = df_line(&c, "fat32", "(fls/fcat)", ktot, kused, kfree);
    }

    // kvfs lives in the kernel heap and keeps no size or use count
    return _sa(out, p, mx, "/ (kvfs) is held in ram and has no size of its own: see free\n");
}

int LinuxCmds::cmd_du(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    const char* path = (argc > 1) ? argv[1] : ".";
    KVFSStatInfo ds;
    if (KVFS::StatInfo(path, &ds, false) != KVFS_OK) return _sa(out, 0, mx, "du: cannot access\n");

    int p = 0;
    // same shallow accounting as before (the directory's own size plus its
    // immediate children), now through StatInfo/ListNode so a mounted dir works.
    unsigned int total = (unsigned int)ds.size;
    if (ds.type == KVFS_DIR || ds.type == KVFS_MOUNTPOINT) {
        int start = 0;
        for (;;) {
            KVFSEntry ent[4];
            int next = 0;
            int got = KVFS::ListNode(path, start, ent, 4, &next, nullptr, nullptr);
            if (got <= 0) break;
            for (int i = 0; i < got; i++) {
                PathBuf cpath;
                VfsWalk::JoinPath(cpath, KVFS_MAX_PATH, path, ent[i].name);
                KVFSStatInfo cs;
                if (KVFS::StatInfo(cpath, &cs, true) == KVFS_OK) total += (unsigned int)cs.size;
            }
            if (next <= start) break;
            start = next;
        }
    }
    p = _sau(out, p, mx, total);
    p = _sac(out, p, mx, '\t');
    p = _sa(out, p, mx, path);
    p = _sac(out, p, mx, '\n');
    return p;
}

int LinuxCmds::cmd_ln(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 3) return _sa(out, 0, mx, "Usage: ln -s <target> <link>\n");
    bool soft = false;
    const char* args[2]; int ai = 0;
    for (int i = 1; i < argc; i++) {
        if (_seq(argv[i], "-s")) soft = true;
        else if (argv[i][0] != '-' && ai < 2) args[ai++] = argv[i];
    }
    if (!soft) return lc_fail(out, mx, "ln", nullptr, "only symbolic links are supported (-s)");
    if (ai < 2) return lc_fail(out, mx, "ln", nullptr, "missing operands");

    KVFSStatInfo si;
    if (KVFS::StatInfo(args[1], &si, true) == KVFS_OK) return lc_fail(out, mx, "ln", args[1], "file exists");
    int err = KVFS::Symlink(args[1], args[0]);
    if (err != KVFS_OK) return lc_fail(out, mx, "ln", args[1], lc_kvfs_why(err));
    return 0;
}

int LinuxCmds::cmd_find(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    const char* path = ".";
    const char* pattern = "*";
    for (int i = 1; i < argc; i++) {
        if (_seq(argv[i], "-name") && i + 1 < argc) pattern = argv[++i];
        else if (argv[i][0] != '-') path = argv[i];
    }

    // VfsWalk::Find calls today's KVFS::Find on a KVFS path (byte-identical
    // result set/order) and walks a mounted volume otherwise.
    static char names[32][KVFS_MAX_NAME];
    int count = VfsWalk::Find(path, pattern, names, 32);

    int p = 0;
    for (int i = 0; i < count && p < mx - 1; i++) {
        p = _sa(out, p, mx, names[i]);
        p = _sac(out, p, mx, '\n');
    }
    return p;
}

int LinuxCmds::cmd_grep(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    static const char* usage = "Usage: grep [-ivcn] <pattern> [file...]  (plain text, no regex)\n";
    bool icase = false, invert = false, count_only = false, numbers = false;
    const char* pattern = nullptr;
    int ai = 1;
    for (; ai < argc && !pattern; ai++) {
        const char* a = argv[ai];
        if (_seq(a, "-e")) { if (++ai < argc) pattern = argv[ai]; }
        else if (a[0] == '-' && a[1]) {
            for (int j = 1; a[j]; j++) {
                if (a[j] == 'i') icase = true;
                else if (a[j] == 'v') invert = true;
                else if (a[j] == 'c') count_only = true;
                else if (a[j] == 'n') numbers = true;
                else return _sa(out, 0, mx, usage);
            }
        } else pattern = a;
    }
    if (!pattern) return _sa(out, 0, mx, usage);

    const int plen = _slen(pattern);
    const int nfiles = argc - ai;
    int p = 0, total = 0;
    bool failed = false;
    for (int fi = ai; fi < argc || (nfiles == 0 && fi == ai); fi++) {
        const char* file = fi < argc ? argv[fi] : nullptr;
        LcText t; const char* why = "";
        if (!lc_text_open(file, &t, &why)) {
            p += lc_fail(out + p, mx - p, "grep", file, why);
            failed = true;
            continue;
        }
        int pos = 0, n = 0, lineno = 0, hits = 0;
        const char* line = nullptr;
        while (lc_line(t.data, t.len, &pos, &line, &n)) {
            lineno++;
            bool found = false;
            for (int j = 0; j + plen <= n && !found; j++) {
                int k = 0;
                while (k < plen && (icase ? lc_lower(line[j + k]) == lc_lower(pattern[k])
                                          : line[j + k] == pattern[k])) k++;
                found = (k == plen);
            }
            if (found == invert) continue;
            hits++;
            if (count_only) continue;
            if (nfiles > 1) { p = _sa(out, p, mx, file); p = _sac(out, p, mx, ':'); }
            if (numbers) { p = _sai(out, p, mx, lineno); p = _sac(out, p, mx, ':'); }
            p = lc_copy(out, p, mx, line, n);
            p = _sac(out, p, mx, '\n');
        }
        if (count_only) {
            if (nfiles > 1) { p = _sa(out, p, mx, file); p = _sac(out, p, mx, ':'); }
            p = _sai(out, p, mx, hits);
            p = _sac(out, p, mx, '\n');
        }
        p = lc_note_cut(out, p, mx, "grep", t);
        total += hits;
    }
    // 1 = no line matched, 2 = a file could not be read, as on linux
    if (failed) KuronoShell::SetExitStatus(2);
    else if (!total) KuronoShell::SetExitStatus(1);
    return p;
}

int LinuxCmds::cmd_which(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    if (argc < 2) return _sa(out, 0, mx, "Usage: which <command>\n");
    static const char* dirs[] = { "/system/bin/", "/usr/bin/", "/bin/", "/kurono/bin/" };
    int p = 0;
    if (sh->FindCommand(argv[1])) {
        p = _sa(out, p, mx, argv[1]);
        return _sa(out, p, mx, ": shell built-in\n");
    }
    for (int d = 0; d < 4; d++) {
        char path[160];
        int q = _sa(path, 0, sizeof(path), dirs[d]);
        _sa(path, q, sizeof(path), argv[1]);
        if (!KVFS::Exists(path)) continue;
        p = _sa(out, p, mx, path);
        return _sac(out, p, mx, '\n');
    }
    return lc_fail(out, mx, "which", argv[1], "not found");
}

int LinuxCmds::cmd_tee(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    int in_len = 0;
    const char* in = KuronoShell::PipeInput(&in_len);
    bool append = argc > 1 && _seq(argv[1], "-a");
    int first = append ? 2 : 1;
    if (argc <= first) return _sa(out, 0, mx, "Usage: command | tee [-a] <file...>\n");
    if (!in) return lc_fail(out, mx, "tee", nullptr, "nothing piped in, nothing written");

    int p = lc_copy(out, 0, mx, in, in_len);
    for (int i = first; i < argc; i++) {
        int err = KVFS_OK;
        if (append && KVFS::Exists(argv[i])) {
            LcText old; const char* why = "";
            if (!lc_text_open(argv[i], &old, &why) || old.cut) {
                p += lc_fail(out + p, mx - p, "tee", argv[i], old.cut ? "too big to append to" : why);
                continue;
            }
            char* both = (char*)KernelHeap::Alloc((uint32_t)(old.len + in_len) + 1);
            if (!both) { p += lc_fail(out + p, mx - p, "tee", argv[i], "out of memory"); continue; }
            for (int k = 0; k < old.len; k++) both[k] = old.data[k];
            for (int k = 0; k < in_len; k++) both[old.len + k] = in[k];
            err = KVFS::WriteFile(argv[i], both, (uint32_t)(old.len + in_len));
            KernelHeap::Free(both);
        } else {
            err = KVFS::WriteFile(argv[i], in, (uint32_t)in_len);
        }
        if (err < 0) p += lc_fail(out + p, mx - p, "tee", argv[i], lc_kvfs_why(err));
    }
    return p;
}

struct LcSlice { const char* s; int n; };

static int lc_slice_cmp(const LcSlice& a, const LcSlice& b, bool numeric) {
    if (numeric) {
        long long v[2] = { 0, 0 };
        const LcSlice* x[2] = { &a, &b };
        for (int k = 0; k < 2; k++) {
            int i = 0; bool neg = false;
            while (i < x[k]->n && (x[k]->s[i] == ' ' || x[k]->s[i] == '\t')) i++;
            if (i < x[k]->n && x[k]->s[i] == '-') { neg = true; i++; }
            while (i < x[k]->n && x[k]->s[i] >= '0' && x[k]->s[i] <= '9' && v[k] < (1ll << 58))
                v[k] = v[k] * 10 + (x[k]->s[i++] - '0');
            if (neg) v[k] = -v[k];
        }
        if (v[0] != v[1]) return v[0] < v[1] ? -1 : 1;
    }
    int m = a.n < b.n ? a.n : b.n;
    for (int i = 0; i < m; i++)
        if (a.s[i] != b.s[i]) return (unsigned char)a.s[i] < (unsigned char)b.s[i] ? -1 : 1;
    return a.n - b.n;
}

int LinuxCmds::cmd_sort(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    bool rev = false, numeric = false, uniq = false;
    const char* file = nullptr;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (a[0] != '-' || !a[1]) { file = a; continue; }
        for (int j = 1; a[j]; j++) {
            if (a[j] == 'r') rev = true;
            else if (a[j] == 'n') numeric = true;
            else if (a[j] == 'u') uniq = true;
            else return _sa(out, 0, mx, "Usage: sort [-rnu] [file]\n");
        }
    }
    LcText t; const char* why = "";
    if (!lc_text_open(file, &t, &why)) return lc_fail(out, mx, "sort", file, why);
    if (t.cut) return lc_fail(out, mx, "sort", file, "file bigger than 1 MB, not sorted");

    int count = 0, pos = 0, n = 0;
    const char* line = nullptr;
    while (lc_line(t.data, t.len, &pos, &line, &n)) count++;
    if (!count) return 0;
    LcSlice* v = (LcSlice*)KernelHeap::Alloc((uint32_t)count * 2u * sizeof(LcSlice));
    if (!v) return lc_fail(out, mx, "sort", nullptr, "out of memory");
    LcSlice* tmp = v + count;
    pos = 0;
    for (int i = 0; lc_line(t.data, t.len, &pos, &line, &n); i++) { v[i].s = line; v[i].n = n; }

    // merge sort, bottom up: stable and no recursion on the kernel stack
    for (int w = 1; w < count; w *= 2) {
        for (int lo = 0; lo < count; lo += 2 * w) {
            int mid = lo + w < count ? lo + w : count;
            int hi = lo + 2 * w < count ? lo + 2 * w : count;
            int i = lo, j = mid, k = lo;
            while (i < mid && j < hi) tmp[k++] = lc_slice_cmp(v[j], v[i], numeric) < 0 ? v[j++] : v[i++];
            while (i < mid) tmp[k++] = v[i++];
            while (j < hi) tmp[k++] = v[j++];
        }
        for (int i = 0; i < count; i++) v[i] = tmp[i];
    }

    int p = 0;
    const LcSlice* last = nullptr;
    for (int i = 0; i < count && p < mx - 1; i++) {
        const LcSlice& s = v[rev ? count - 1 - i : i];
        if (uniq && last && lc_slice_cmp(*last, s, numeric) == 0) continue;
        last = &s;
        p = lc_copy(out, p, mx, s.s, s.n);
        p = _sac(out, p, mx, '\n');
    }
    KernelHeap::Free(v);
    return p;
}

int LinuxCmds::cmd_uniq(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    bool counts = false;
    const char* file = nullptr;
    for (int i = 1; i < argc; i++) {
        if (_seq(argv[i], "-c")) counts = true;
        else if (argv[i][0] == '-' && argv[i][1]) return _sa(out, 0, mx, "Usage: uniq [-c] [file]\n");
        else file = argv[i];
    }
    LcText t; const char* why = "";
    if (!lc_text_open(file, &t, &why)) return lc_fail(out, mx, "uniq", file, why);

    int p = 0, pos = 0, n = 0, run = 0;
    const char* line = nullptr;
    LcSlice prev = { nullptr, 0 };
    bool more = true;
    while (more) {
        more = lc_line(t.data, t.len, &pos, &line, &n);
        LcSlice cur = { line, n };
        if (more && run && lc_slice_cmp(prev, cur, false) == 0) { run++; continue; }
        if (run) {
            if (counts) { p = _sa(out, p, mx, "  "); p = _sai(out, p, mx, run); p = _sac(out, p, mx, ' '); }
            p = lc_copy(out, p, mx, prev.s, prev.n);
            p = _sac(out, p, mx, '\n');
        }
        prev = cur;
        run = 1;
    }
    return lc_note_cut(out, p, mx, "uniq", t);
}

// expand a tr set: plain characters, a-z ranges, \n \t \\.
static int lc_tr_set(const char* s, unsigned char* set, int max) {
    int n = 0;
    auto take = [](const char*& p) -> unsigned char {
        char c = *p++;
        if (c == '\\' && *p) {
            c = *p++;
            if (c == 'n') c = '\n'; else if (c == 't') c = '\t';
        }
        return (unsigned char)c;
    };
    while (*s && n < max) {
        unsigned char a = take(s);
        if (*s == '-' && s[1]) {
            s++;
            unsigned char b = take(s);
            for (int c = a; c <= b && n < max; c++) set[n++] = (unsigned char)c;
        } else set[n++] = a;
    }
    return n;
}

int LinuxCmds::cmd_tr(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    static const char* usage = "Usage: command | tr <set1> <set2>  |  tr -d <set1>  |  tr -s <set1>\n";
    bool del = argc > 1 && _seq(argv[1], "-d");
    bool squeeze = argc > 1 && _seq(argv[1], "-s");
    if (argc != 3 && !(del && argc == 3)) return _sa(out, 0, mx, usage);
    int in_len = 0;
    const char* in = KuronoShell::PipeInput(&in_len);
    if (!in) return lc_fail(out, mx, "tr", nullptr, "nothing piped in");

    unsigned char a[256], b[256];
    int na = lc_tr_set((del || squeeze) ? argv[2] : argv[1], a, 256);
    int nb = (del || squeeze) ? 0 : lc_tr_set(argv[2], b, 256);
    if (!del && !squeeze && !nb) return _sa(out, 0, mx, usage);

    int p = 0, last = -1;
    for (int i = 0; i < in_len && p < mx - 1; i++) {
        unsigned char c = (unsigned char)in[i];
        int at = -1;
        for (int k = 0; k < na; k++) if (a[k] == c) { at = k; break; }
        if (at >= 0) {
            if (del) continue;
            if (squeeze && last == c) continue;
            if (!squeeze) c = b[at < nb ? at : nb - 1];
        }
        last = (unsigned char)in[i];
        out[p++] = (char)c;
    }
    out[p] = 0;
    return p;
}

//  system commands

// real process list: pids, names, total cpu time (user + system, from the
// timer-irq accounting) and resident memory, sorted by pid.
int LinuxCmds::cmd_ps(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    SchedulerProcessSnapshot snaps[64];
    int n = Scheduler::GetProcessSnapshot(snaps, 64);
    for (int i = 1; i < n; i++) {
        SchedulerProcessSnapshot k = snaps[i];
        int j = i - 1;
        while (j >= 0 && snaps[j].pid > k.pid) { snaps[j + 1] = snaps[j]; j--; }
        snaps[j + 1] = k;
    }
    int p = _sa(out, 0, mx, "  PID TTY          TIME     RSS CMD\n");
    for (int i = 0; i < n; i++) {
        const SchedulerProcessSnapshot& s = snaps[i];
        if (s.pid == 0) continue;
        if (s.flags & PROCESS_FLAG_THREAD) continue;
        uint64_t ums = 0, sms = 0, tms = 0;
        hal_pid_cpu_ms(s.pid, &ums, &sms, &tms);
        uint32_t rss_kb = s.memory_kb;
        if ((s.flags & PROCESS_FLAG_USER) && s.address_space) {
            MemAcct::SpaceMem sm;
            if (MemAcct::QuerySpace(s.address_space, 900u, &sm, false)) rss_kb = (uint32_t)sm.rss_kb;
        }
        p = _sa(out, p, mx, "  ");
        p = _sai(out, p, mx, (int)s.pid);
        for (int k = (s.pid < 10 ? 4 : (s.pid < 100 ? 3 : (s.pid < 1000 ? 2 : 1))); k > 0; k--) p = _sac(out, p, mx, ' ');
        p = _sa(out, p, mx, "?     ");
        uint32_t secs = (uint32_t)(tms / 1000ull);
        if (secs >= 3600u) p = _sai(out, p, mx, (int)(secs / 3600u)); else p = _sac(out, p, mx, '0');
        p = _sac(out, p, mx, ':');
        { uint32_t m = (secs / 60u) % 60u; if (m < 10) p = _sac(out, p, mx, '0'); p = _sai(out, p, mx, (int)m); }
        p = _sac(out, p, mx, ':');
        { uint32_t ss = secs % 60u; if (ss < 10) p = _sac(out, p, mx, '0'); p = _sai(out, p, mx, (int)ss); }
        p = _sa(out, p, mx, " ");
        for (int k = (rss_kb < 10 ? 7 : (rss_kb < 100 ? 6 : (rss_kb < 1000 ? 5 : (rss_kb < 10000 ? 4 : 3)))); k > 0; k--) p = _sac(out, p, mx, ' ');
        p = _sau(out, p, mx, rss_kb);
        p = _sa(out, p, mx, " ");
        p = _sa(out, p, mx, s.name[0] ? s.name : "process");
        p = _sac(out, p, mx, '\n');
        if (p > mx - 160) break;
    }
    return p;
}

// "9", "KILL" or "SIGKILL" to a number, -1 when unknown
static int lc_signal(const char* s) {
    if (lc_arg_is_decimal_pos(s)) { int v = _atoi(s); return v <= 64 ? v : -1; }
    if (s[0] == 'S' && s[1] == 'I' && s[2] == 'G') s += 3;
    static const struct { const char* n; int v; } tab[] = {
        {"HUP", 1}, {"INT", 2}, {"QUIT", 3}, {"ILL", 4}, {"ABRT", 6}, {"BUS", 7}, {"FPE", 8},
        {"KILL", 9}, {"USR1", 10}, {"SEGV", 11}, {"USR2", 12}, {"PIPE", 13}, {"ALRM", 14},
        {"TERM", 15}, {"CHLD", 17}, {"CONT", 18}, {"STOP", 19}, {"TSTP", 20}, {"WINCH", 28},
    };
    for (unsigned i = 0; i < sizeof(tab) / sizeof(tab[0]); i++)
        if (_seq(s, tab[i].n)) return tab[i].v;
    return -1;
}

int LinuxCmds::cmd_kill(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    int sig = 15, ai = 1;
    if (ai < argc && argv[ai][0] == '-' && argv[ai][1]) {
        const char* s = argv[ai] + 1;
        if (_seq(argv[ai], "-s") && ai + 1 < argc) s = argv[++ai];
        ai++;
        sig = lc_signal(s);
        if (sig < 0) return lc_fail(out, mx, "kill", s, "unknown signal");
    }
    if (ai >= argc) return _sa(out, 0, mx, "Usage: kill [-SIGNAL] <pid...>\n");

    int p = 0;
    for (; ai < argc; ai++) {
        if (!lc_arg_is_decimal_pos(argv[ai])) { p += lc_fail(out + p, mx - p, "kill", argv[ai], "not a pid"); continue; }
        int pid = _atoi(argv[ai]);
        if (pid < 4) { p += lc_fail(out + p, mx - p, "kill", argv[ai], "cannot signal a system process"); continue; }
        // really signal the Linux process, like `kos kill` does
        bool hit = false;
        for (int i = 0; i < LINUX_MAX_PROCS && !hit; i++) {
            LinuxProcess* lp = LinuxSyscall::GetProcess(i);
            if (!lp || !lp->active || lp->exited || lp->pid != (uint32_t)pid) continue;
            if (lp->task && lp->task->is_thread()) continue;   // threads are not processes
            hit = true;
            if (sig == 0) continue;   // signal 0 only asks whether it exists
            LinuxSyscall::PostSignalIdx(i, sig);
            p = _sa(out, p, mx, "kill: sent signal ");
            p = _sai(out, p, mx, sig);
            p = _sa(out, p, mx, " to ");
            p = _sai(out, p, mx, pid);
            p = _sac(out, p, mx, '\n');
        }
        if (!hit) p += lc_fail(out + p, mx - p, "kill", argv[ai], "no such linux process");
    }
    return p;
}

// the same strings uname(2) hands a 64 bit program (ls_fs.cpp sys_uname, then
// linux_syscall_x64.cpp sets machine)
int LinuxCmds::cmd_uname(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    bool s = false, n = false, r = false, v = false, m = false, o = false;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-' || !argv[i][1]) return lc_fail(out, mx, "uname", argv[i], "extra operand");
        for (int j = 1; argv[i][j]; j++) {
            switch (argv[i][j]) {
                case 'a': s = n = r = v = m = o = true; break;
                case 's': s = true; break;
                case 'n': n = true; break;
                case 'r': r = true; break;
                case 'v': v = true; break;
                case 'm': m = true; break;
                case 'o': o = true; break;
                default:  return _sa(out, 0, mx, "Usage: uname [-asnrvmo]\n");
            }
        }
    }
    if (!(s || n || r || v || m || o)) s = true;

    char host[32];
    KLSConfig* kc = KLS::GetConfig();
    int h = 0;
    if (kc) for (; h < (int)sizeof(host) - 1 && kc->hostname[h]; h++) host[h] = kc->hostname[h];
    host[h] = 0;

    int p = 0;
    auto put = [&](bool on, const char* word) {
        if (!on) return;
        if (p) p = _sac(out, p, mx, ' ');
        p = _sa(out, p, mx, word);
    };
    put(s, "Linux");
    put(n, host[0] ? host : "kurono");
    put(r, "6.1.0-kurono");
    put(v, "#1 SMP Kurono OS Linux Subsystem");
    put(m, "x86_64");
    put(o, "Kurono");
    return _sac(out, p, mx, '\n');
}

int LinuxCmds::cmd_uptime(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    uint64_t seconds = Timer::GetRealMs64() / 1000ull;
    uint32_t days = (uint32_t)(seconds / 86400);
    uint32_t hours = (uint32_t)((seconds % 86400) / 3600);
    uint32_t minutes = (uint32_t)((seconds % 3600) / 60);
    uint32_t secs = (uint32_t)(seconds % 60);

    int p = _sa(out, 0, mx, "up ");
    if (days) { p = _sau(out, p, mx, days); p = _sa(out, p, mx, days == 1 ? " day, " : " days, "); }
    p = _sau(out, p, mx, hours);
    p = _sac(out, p, mx, ':');
    if (minutes < 10) p = _sac(out, p, mx, '0');
    p = _sau(out, p, mx, minutes);
    p = _sac(out, p, mx, ':');
    if (secs < 10) p = _sac(out, p, mx, '0');
    p = _sau(out, p, mx, secs);
    return _sac(out, p, mx, '\n');
}

int LinuxCmds::cmd_whoami(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)argc; (void)argv;
    const char* u = sh->GetVar("USER");
    int p = _sa(out, 0, mx, u ? u : "user");
    return _sac(out, p, mx, '\n');
}

int LinuxCmds::cmd_hostname(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)argc; (void)argv;
    const char* h = sh->GetVar("HOSTNAME");
    int p = _sa(out, 0, mx, h ? h : "kurono-machine");
    return _sac(out, p, mx, '\n');
}

int LinuxCmds::cmd_date(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    DateTime dt = TimeManager::NowUTCDateTime();
    static const char* dow_names[] = {"Mon","Tue","Wed","Thu","Fri","Sat","Sun"};
    static const char* mon_names[] = {"","Jan","Feb","Mar","Apr","May","Jun",
                                       "Jul","Aug","Sep","Oct","Nov","Dec"};
    int p = 0;
    if (dt.dow >= 1 && dt.dow <= 7)
        p = _sa(out, p, mx, dow_names[dt.dow - 1]);
    p = _sac(out, p, mx, ' ');
    if (dt.mon >= 1 && dt.mon <= 12)
        p = _sa(out, p, mx, mon_names[dt.mon]);
    p = _sac(out, p, mx, ' ');
    if (dt.dom < 10) p = _sac(out, p, mx, ' ');
    p = _sai(out, p, mx, dt.dom);
    p = _sac(out, p, mx, ' ');
    if (dt.h < 10) p = _sac(out, p, mx, '0');
    p = _sai(out, p, mx, dt.h);
    p = _sac(out, p, mx, ':');
    if (dt.m < 10) p = _sac(out, p, mx, '0');
    p = _sai(out, p, mx, dt.m);
    p = _sac(out, p, mx, ':');
    if (dt.s < 10) p = _sac(out, p, mx, '0');
    p = _sai(out, p, mx, dt.s);
    p = _sa(out, p, mx, " UTC ");
    p = _sai(out, p, mx, dt.year);
    p = _sac(out, p, mx, '\n');
    return p;
}

// numbers right aligned in a column
static int lc_col(char* out, int p, int mx, uint64_t v, int width) {
    char t[24];
    int n = _sa64(t, 0, sizeof(t), v);
    for (int i = n; i < width; i++) p = _sac(out, p, mx, ' ');
    return _sa(out, p, mx, t);
}

int LinuxCmds::cmd_free(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    uint64_t div = 1;
    for (int i = 1; i < argc; i++) {
        if (_seq(argv[i], "-m") || _seq(argv[i], "-h")) div = 1024;
        else if (!_seq(argv[i], "-k")) return _sa(out, 0, mx, "Usage: free [-k|-m]\n");
    }
    MemAcct::SysMem m;
    MemAcct::QuerySystem(&m);

    int p = _sa(out, 0, mx, div == 1 ? "kB          total        used        free\n"
                                     : "MB          total        used        free\n");
    p = _sa(out, p, mx, "Mem:  ");
    p = lc_col(out, p, mx, m.total_kb / div, 11);
    p = lc_col(out, p, mx, m.used_kb / div, 12);
    p = lc_col(out, p, mx, m.free_kb / div, 12);
    p = _sa(out, p, mx, "\nof the used: kernel heap arena ");
    p = _sa64(out, p, mx, m.heap_arena_kb / div);
    p = _sa(out, p, mx, ", shared memory ");
    p = _sa64(out, p, mx, m.shm_kb / div);
    p = _sa(out, p, mx, "\nram installed: ");
    p = _sa64(out, p, mx, m.installed_kb / div);
    return _sac(out, p, mx, '\n');
}

static int lc_kvfs_tail_into_out(const char* path, char* out, int mx,
                                 int chars_hint_before,
                                 const char* banner_line) {
    if (!path || !out || mx < 96) return 0;
    int p = 0;
    if (banner_line && banner_line[0])
        p = _sa(out, p, mx, banner_line);

    KVFSStatInfo lst;
    if (KVFS::StatInfo(path, &lst, false) != KVFS_OK || lst.type != KVFS_FILE) {
        p = _sa(out, p, mx, "Log file ");
        p = _sa(out, p, mx, path);
        p = _sa(out, p, mx, " is missing (logging uses KVFS after init).\n");
        return p;
    }
    uint32_t fsz = (uint32_t)lst.size;
    if (fsz == 0) {
        p = _sa(out, p, mx, "(empty log file)\n");
        return p;
    }

    int space_after_banner = mx - p - 2;
    if (space_after_banner < 32)
        return p;

    int slab_cap = space_after_banner;
    if (slab_cap > 7680)
        slab_cap = 7680;

    int hint = chars_hint_before;
    if (hint < 512)
        hint = 512;
    if (hint > slab_cap)
        hint = slab_cap;

    uint32_t start_byte = hint >= (int)fsz ? 0u : (fsz - (uint32_t)hint);

    int fd = KVFS::Open(path, 1);
    if (fd < 0) {
        p = _sa(out, p, mx, "Could not open log.\n");
        return p;
    }
    KVFS::Seek(fd, (int32_t)start_byte, 0);

    uint8_t* slab = (uint8_t*)KernelHeap::Alloc((uint32_t)(slab_cap + 8));
    if (!slab) {
        KVFS::Close(fd);
        p = _sa(out, p, mx, "Not enough heap for log tail.\n");
        return p;
    }

    int rr = KVFS::Read(fd, slab, (uint32_t)slab_cap);
    KVFS::Close(fd);

    slab[slab_cap] = 0;
    int body_off = 0;
    int body_len = rr;
    if (start_byte > 0 && rr > 0) {
        while (body_off < rr && slab[body_off] != '\n')
            body_off++;
        if (body_off < rr && slab[body_off] == '\n')
            body_off++;
        body_len = rr - body_off;
    }
    int copy_budget = mx - p - 1;
    int copy_len = body_len > copy_budget ? copy_budget : body_len;
    for (int i = 0; i < copy_len; i++)
        out[p++] = (char)slab[body_off + i];
    KernelHeap::Free(slab);
    if (copy_len <= 0) {
        p = _sa(out, p, mx, "(no tail lines in window)\n");
        return p;
    }
    if (p <= 0 || out[p - 1] != '\n')
        p = _sac(out, p, mx, '\n');
    out[p] = 0;
    return p;
}

int LinuxCmds::cmd_journal(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;

    const char* log_path = "/kurono/var/log/system.log";
    int approx_lines = 120;

    if (argc >= 2 && lc_arg_is_decimal_pos(argv[1]))
        approx_lines = _atoi(argv[1]);
    else if (argc >= 2)
        log_path = argv[1];

    if (argc >= 3) {
        if (lc_arg_is_decimal_pos(argv[1])) {
            approx_lines = _atoi(argv[1]);
            log_path = argv[2];
        } else if (lc_arg_is_decimal_pos(argv[2])) {
            log_path = argv[1];
            approx_lines = _atoi(argv[2]);
        } else {
            log_path = argv[2];
        }
    }

    if (approx_lines < 8)
        approx_lines = 8;
    if (approx_lines > 2000)
        approx_lines = 2000;

    int hint = approx_lines * 112;
    if (hint > mx * 48)
        hint = mx * 48;
    char banner[192];
    int bp = _sa(banner, 0, sizeof(banner), "=== tail ");
    bp = _sa(banner, bp, sizeof(banner), log_path);
    bp = _sa(banner, bp, sizeof(banner), " ===\n");
    return lc_kvfs_tail_into_out(log_path, out, mx, hint, banner);
}

// live fat32 mount plumbing
// the fat32 driver is block-device agnostic (byte-offset callbacks); this
// wires it to a real backing store so `mount fat32` gives a browsable volume:
// nvme (the esp / any fat partition found by the installer's scanner) or a
// usb mass-storage stick (the new bot path in drivers/usb.cpp).
enum LcFatBacking { LC_FAT_NONE = 0, LC_FAT_NVME = 1, LC_FAT_USB = 2 };
static LcFatBacking g_fat_backing = LC_FAT_NONE;
static uint64_t g_fat_part_lba = 0;      // partition start lba (display)
static int g_fat_usb_dev = -1;

// byte-granular nvme access through a sector bounce (same shape as the
// installer's callbacks, kept local so this file stays self-contained).
static bool lc_nvme_bytes(uint64_t off, uint32_t len, void* buf, bool write) {
    if (!NVMe::IsDetected() || !buf || len == 0) return false;
    uint32_t ss = NVMe::GetLBASize(); if (!ss) ss = 512;
    uint64_t first = off / ss;
    uint64_t last  = (off + (uint64_t)len - 1) / ss;
    uint32_t sectors = (uint32_t)(last - first + 1);
    uint8_t* tmp = (uint8_t*)KernelHeap::Alloc(sectors * ss);
    if (!tmp) return false;
    bool ok = NVMe::Read(first, sectors, tmp);
    if (ok) {
        uint32_t in = (uint32_t)(off % ss);
        if (write) {
            const uint8_t* s = (const uint8_t*)buf;
            for (uint32_t i = 0; i < len; i++) tmp[in + i] = s[i];
            ok = NVMe::Write(first, sectors, tmp);
            if (ok) NVMe::Flush();
        } else {
            uint8_t* d = (uint8_t*)buf;
            for (uint32_t i = 0; i < len; i++) d[i] = tmp[in + i];
        }
    }
    KernelHeap::Free(tmp);
    return ok;
}
static int lc_fat_nvme_read(uint64_t off, uint32_t len, void* buf, void*) {
    return lc_nvme_bytes(off, len, buf, false) ? 0 : -1;
}
static int lc_fat_nvme_write(uint64_t off, uint32_t len, const void* buf, void*) {
    return lc_nvme_bytes(off, len, (void*)buf, true) ? 0 : -1;
}

// byte-granular usb mass-storage access through a block bounce
static bool lc_usb_bytes(uint64_t off, uint32_t len, void* buf, bool write) {
    int dev = g_fat_usb_dev;
    if (!USB::MsdIsReady(dev) || !buf || len == 0) return false;
    uint32_t bs = USB::MsdBlockSize(dev); if (!bs) return false;
    uint64_t first = off / bs;
    uint64_t last  = (off + (uint64_t)len - 1) / bs;
    uint32_t blocks = (uint32_t)(last - first + 1);
    uint8_t* tmp = (uint8_t*)KernelHeap::Alloc(blocks * bs);
    if (!tmp) return false;
    bool ok = USB::MsdRead(dev, first, blocks, tmp);
    if (ok) {
        uint32_t in = (uint32_t)(off % bs);
        if (write) {
            const uint8_t* s = (const uint8_t*)buf;
            for (uint32_t i = 0; i < len; i++) tmp[in + i] = s[i];
            ok = USB::MsdWrite(dev, first, blocks, tmp);
        } else {
            uint8_t* d = (uint8_t*)buf;
            for (uint32_t i = 0; i < len; i++) d[i] = tmp[in + i];
        }
    }
    KernelHeap::Free(tmp);
    return ok;
}
static int lc_fat_usb_read(uint64_t off, uint32_t len, void* buf, void*) {
    return lc_usb_bytes(off, len, buf, false) ? 0 : -1;
}
static int lc_fat_usb_write(uint64_t off, uint32_t len, const void* buf, void*) {
    return lc_usb_bytes(off, len, (void*)buf, true) ? 0 : -1;
}

// find a fat partition start on a usb stick: whole-disk fat first (Mount
// validates the bpb), then the mbr partition table's fat-type entries.
static bool lc_mount_fat_usb(int dev, bool ro, uint64_t* out_lba) {
    Fat32BlockWrite wr = ro ? nullptr : lc_fat_usb_write;
    g_fat_usb_dev = dev;
    uint32_t bs = USB::MsdBlockSize(dev);
    if (!bs) return false;
    if (FAT32::Mount(lc_fat_usb_read, wr, nullptr, 0) == 0) {
        *out_lba = 0;
        return true;
    }
    uint8_t* mbr = (uint8_t*)KernelHeap::Alloc(bs);
    if (!mbr) return false;
    bool ok = false;
    if (USB::MsdRead(dev, 0, 1, mbr) && bs >= 512 &&
        mbr[510] == 0x55 && mbr[511] == 0xAA) {
        for (int i = 0; i < 4 && !ok; i++) {
            const uint8_t* e = mbr + 446 + i * 16;
            uint8_t ptype = e[4];
            uint32_t start = (uint32_t)e[8] | ((uint32_t)e[9] << 8) |
                             ((uint32_t)e[10] << 16) | ((uint32_t)e[11] << 24);
            if (!start) continue;
            // fat16/fat32 mbr partition ids
            if (ptype == 0x0B || ptype == 0x0C || ptype == 0x0E || ptype == 0x06) {
                if (FAT32::Mount(lc_fat_usb_read, wr, nullptr,
                                 (uint64_t)start * bs) == 0) {
                    *out_lba = start;
                    ok = true;
                }
            }
        }
    }
    KernelHeap::Free(mbr);
    return ok;
}

// this mounts any partition by name, such as sda2, through the real partition scan,
// and hands the right driver a BlockDev-backed byte callback.
static int g_mnt_bdev = -1;

static int lc_vol_read(uint64_t off, uint32_t len, void* buf, void* ctx) {
    return BlockDev::ReadBytes((int)(uintptr_t)ctx - 1, off, len, buf) ? 0 : -1;
}

static int lc_bd_read(uint64_t off, uint32_t len, void* buf, void* ctx) {
    (void)ctx;
    return BlockDev::ReadBytes(g_mnt_bdev, off, len, buf) ? 0 : -1;
}
static int lc_bd_write(uint64_t off, uint32_t len, const void* buf, void* ctx) {
    (void)ctx;
    return BlockDev::WriteBytes(g_mnt_bdev, off, len, buf) ? 0 : -1;
}
// flush for the journal: the mounted volume's own cache barrier, through its AHCI port or
// NVMe controller.
static bool lc_bd_flush(void* ctx) {
    (void)ctx;
    return BlockDev::Flush(g_mnt_bdev);
}

// a usb disk can register after the installer's boot scan. refresh the disk
// and partition lists once whenever the block registry changed.
static uint32_t g_lc_bd_gen = 0;
static void lc_refresh_disks() {
    if (BlockDev::Generation() == g_lc_bd_gen) return;
    Installer::Rescan();
    g_lc_bd_gen = BlockDev::Generation();
}

// what the shell itself mounted, for the listing and for umount
static char g_ext4_dev[20];
static char g_fat_dev[20];
static bool g_fat_ro = false;

// -o list: only ro and rw mean anything here
static bool lc_mount_opts(const char* opts, bool* ro) {
    while (*opts) {
        if (opts[0] == 'r' && (opts[1] == 'o' || opts[1] == 'w') && (opts[2] == 0 || opts[2] == ',')) {
            *ro = opts[1] == 'o';
            opts += 2;
        } else return false;
        if (*opts == ',') opts++;
    }
    return true;
}

static void lc_mount_cb(const char* path, Ext4Vol* v, uint8_t flags, void* arg) {
    (void)v;
    DfCtx* c = (DfCtx*)arg;
    c->p = _sa(c->out, c->p, c->mx, "ext4 on ");
    c->p = _sa(c->out, c->p, c->mx, path);
    c->p = _sa(c->out, c->p, c->mx, (flags & KM_RO) ? " type ext4 (ro)\n" : " type ext4 (rw)\n");
}

static int lc_mounted(char* out, int mx, const char* fs, const char* dev, bool ro, uint64_t lba) {
    int p = _sa(out, 0, mx, "mounted ");
    p = _sa(out, p, mx, fs);
    p = _sa(out, p, mx, ": ");
    p = _sa(out, p, mx, dev);
    if (lba) { p = _sa(out, p, mx, " @LBA "); p = _sa64(out, p, mx, lba); }
    return _sa(out, p, mx, ro ? " (ro)" : " (rw)");
}

// both drivers: a read-only mount gets no write callback at all, so nothing can
// reach the disk.
static int lc_mount_bd(const char* dev, int bd, uint64_t off, uint64_t lba, bool ext4, bool ro, char* out, int mx);

// ntfs, exfat, btrfs, xfs and another system's ext4 are served by klkl on
// /mnt/<label>, always read-only. kurono.klkl=0 turns it off.
static int lc_mount_klkl(const char* dev, int bd, uint64_t off, const char* fs, char* out, int mx) {
    if (fs[0] == 'b' && fs[1] == 'i')
        return lc_fail(out, mx, "mount", dev, "encrypted with BitLocker, it cannot be read");
    char root[64], why[200];
    const bool got = KlklClient::Mount(dev, fs, root, sizeof(root), why, sizeof(why));
    AdminGate::ForgetReadGrants();
    int p = 0;
    if (fs[0] == 'e' && fs[1] == 'x' && fs[2] == 't' && !g_shell_vol) {
        // els, ecat and cp read through the kernel's own driver
        p = lc_mount_bd(dev, bd, off, 0, true, true, out, mx);
        if (!got) { p = _sa(out, p, mx, "not on /mnt: "); p = _sa(out, p, mx, why); return _sac(out, p, mx, '\n'); }
    } else if (!got) {
        return lc_fail(out, mx, "mount", dev, why);
    }
    p = _sa(out, p, mx, "mounted ");
    p = _sa(out, p, mx, fs);
    p = _sa(out, p, mx, ": ");
    p = _sa(out, p, mx, dev);
    p = _sa(out, p, mx, " on ");
    p = _sa(out, p, mx, root);
    p = _sa(out, p, mx, " (ro)\nread-only: nothing on this volume is written\n");
    return p;
}

static int lc_mount_bd(const char* dev, int bd, uint64_t off, uint64_t lba, bool ext4, bool ro, char* out, int mx) {
    if (ext4 && !lc_shell_legacy()) {
        if (g_shell_vol) return lc_fail(out, mx, "mount", dev, "an ext4 volume is already mounted (umount first)");
        Ext4DevOps ops = {};
        ops.read = lc_vol_read;
        ops.ctx = (void*)(uintptr_t)(bd + 1);
        ops.part_offset = off;
        ops.dev_id = (uint32_t)bd + 1;
        int err = 0;
        g_shell_vol = Ext4Vol::Mount(ops, E4V_RO | E4V_NOLOAD, &err);
        if (!g_shell_vol)
            return lc_fail(out, mx, "mount", dev, err == -16 ? "this volume is already in use by Kurono"
                                                             : "ext4 mount failed (bad superblock?)");
        _scpy(g_ext4_dev, dev, sizeof(g_ext4_dev));
        uint8_t st[2] = { 1, 0 }, inc[4] = { 0, 0, 0, 0 };
        const bool unclean = BlockDev::ReadBytes(bd, off + 1024 + 0x3A, 2, st) && BlockDev::ReadBytes(bd, off + 1024 + 0x60, 4, inc)
                             && (!(st[0] & 1) || (inc[0] & 4));
        int p = lc_mounted(out, mx, "ext4", dev, true, lba);
        p = _sa(out, p, mx, "\nread-only: nothing on this volume is written, and no system path goes to it\n");
        if (unclean) p = _sa(out, p, mx, "not shut down cleanly: its journal is not replayed, the last changes may be missing\n");
        _log_runtime_event("mount", "ext4-mounted-ro", dev);
        return _sa(out, p, mx, "browse with: els /   ecat /FILE   cp /FILE /home/user/\n");
    }
    // another system's fat partition is read-only too (the disk layer refuses the writes anyway)
    if (!ext4 && !ro && !lc_shell_legacy()) {
        BlockDevice* b = BlockDev::Get(bd);
        if (b && b->name[0] == 'n' && NVMe::ForeignListed(off / (b->sector_size ? b->sector_size : 512), 1)) ro = true;
    }
    g_mnt_bdev = bd;
    if (ext4) {
        int mr = ro ? Ext4::MountRo(lc_bd_read, nullptr, off)
                    : Ext4::Mount(lc_bd_read, lc_bd_write, nullptr, off, lc_bd_flush, nullptr);
        if (mr != 0) {
            if (ro && mr == -30)
                return lc_fail(out, mx, "mount", dev, "ext4 journal needs recovery, not mounted read-only. run fsck first");
            return lc_fail(out, mx, "mount", dev, "ext4 mount failed (bad superblock?)");
        }
        _scpy(g_ext4_dev, dev, sizeof(g_ext4_dev));
        int p = lc_mounted(out, mx, "ext4", dev, Ext4::IsReadOnly(), lba);
        // surface the read-only downgrade rather than letting the user
        // discover it when a write silently fails.
        if (Ext4::IsReadOnlyForced()) p = _sa(out, p, mx, "  [unclean fs, journal not replayed]");
        return _sa(out, p, mx, "\nbrowse with: els /   ecat /FILE\n");
    }
    if (FAT32::IsMounted())
        return lc_fail(out, mx, "mount", dev, "a fat32 volume is already mounted (the firmware store may own it)");
    if (FAT32::Mount(lc_bd_read, ro ? nullptr : lc_bd_write, nullptr, off) != 0)
        return lc_fail(out, mx, "mount", dev, "fat32 mount failed (bad bpb?)");
    g_fat_backing = LC_FAT_NVME;
    g_fat_part_lba = lba;
    g_fat_ro = ro;
    _scpy(g_fat_dev, dev, sizeof(g_fat_dev));
    int p = lc_mounted(out, mx, "fat32", dev, ro, lba);
    return _sa(out, p, mx, "\nbrowse with: fls /   fcat /FILE\n");
}

int LinuxCmds::cmd_mount(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    lc_refresh_disks();

    // mount [-t TYPE] [-o ro|rw] [-r] <partition>  (the `mount -t ext4` form).
    // the filesystem is normally detected from the partition; a -t asks for
    // it explicitly and is refused when the detection disagrees, so a typo
    // cannot silently mount the wrong driver.
    const char* force_type = nullptr;
    bool want_ro = false;
    int ai = 1;
    while (ai < argc && argv[ai] && argv[ai][0] == '-') {
        if (_seq(argv[ai], "-t") && ai + 1 < argc) { force_type = argv[ai + 1]; ai += 2; }
        else if (_seq(argv[ai], "-o") && ai + 1 < argc) {
            if (!lc_mount_opts(argv[ai + 1], &want_ro))
                return lc_fail(out, mx, "mount", argv[ai + 1], "unknown option (only ro and rw)");
            ai += 2;
        }
        else if (_seq(argv[ai], "-r") || _seq(argv[ai], "--read-only")) { want_ro = true; ai++; }
        else return lc_fail(out, mx, "mount", argv[ai], "unknown or incomplete option");
    }
    if (ai > 1) { argc -= (ai - 1); argv += (ai - 1); }
    if (argc > 1) AdminGate::ForgetReadGrants();
    static const char* const types[] = { "ext4", "fat32", "ntfs", "ntfs3", "exfat", "btrfs", "xfs" };
    bool known = !force_type;
    for (const char* t : types) if (force_type && _seq(force_type, t)) known = true;
    if (!known) return lc_fail(out, mx, "mount", force_type, "unsupported type (ext4, fat32, ntfs, exfat, btrfs, xfs)");

    // mount <partition>  e.g. `mount sda2` - resolve through the partition scan
    // and dispatch on the detected filesystem.
    if (argc >= 2 && !_seq(argv[1], "fat32")) {
        InstallerPartitionInfo* target = nullptr;
        for (int i = 0; i < Installer::GetPartitionCount(); i++) {
            InstallerPartitionInfo* pt = Installer::GetPartition(i);
            if (pt && pt->present && _seq(pt->name, argv[1])) { target = pt; break; }
        }
        if (!target) {
            // this mounts a whole block device with a filesystem but no partition table, like a
            // loop image or kld0. only the start lba is needed.
            int wd = -1;
            for (int i = 0; i < BlockDev::Count(); i++) {
                BlockDevice* b = BlockDev::Get(i);
                if (b && _seq(b->name, argv[1])) { wd = i; break; }
            }
            if (wd < 0) return lc_fail(out, mx, "mount", argv[1], "no such partition or device (lsblk lists them)");
            uint64_t start = 0;
            if (argc >= 3) {
                if (!lc_arg_is_decimal_pos(argv[2])) return lc_fail(out, mx, "mount", argv[2], "start_lba must be a number");
                for (const char* s = argv[2]; *s; s++) start = start * 10 + (uint64_t)(*s - '0');
            }
            BlockDevice* b = BlockDev::Get(wd);
            const uint32_t ssz = b->sector_size ? b->sector_size : 512;
            if (start >= b->capacity_lba)
                return lc_fail(out, mx, "mount", argv[1], "start_lba is past the end of the device");
            const uint64_t off = start * (uint64_t)ssz;

            bool is_ext4 = false, is_fat = false;
            uint8_t esig[2] = { 0, 0 };
            if (BlockDev::ReadBytes(wd, off + 1024 + 56, 2, esig))
                is_ext4 = (esig[0] == 0x53 && esig[1] == 0xEF);
            uint8_t boot[4] = { 0, 0, 0, 0 };
            if (BlockDev::ReadBytes(wd, off, 4, boot))
                is_fat = (boot[0] == 'F' && boot[1] == 'A' && boot[2] == 'T');
            const bool want_ext4 = force_type ? _seq(force_type, "ext4") : is_ext4;
            const bool want_fat  = force_type ? _seq(force_type, "fat32") : (!is_ext4 && is_fat);
            if (!want_ext4 && !want_fat)
                return lc_fail(out, mx, "mount", argv[1], "unrecognised filesystem (not ext4 or fat32)");
            return lc_mount_bd(b->name, wd, off, start, want_ext4, want_ro, out, mx);
        }
        InstallerDiskInfo* dk = Installer::GetDisk(target->disk_index);
        if (!dk) return lc_fail(out, mx, "mount", argv[1], "partition has no backing disk");

        // resolve the disk name back to a block device index.
        int bd = -1;
        for (int i = 0; i < BlockDev::Count(); i++) {
            BlockDevice* b = BlockDev::Get(i);
            if (b && _seq(b->name, dk->name)) { bd = i; break; }
        }
        if (bd < 0) return lc_fail(out, mx, "mount", argv[1], "backing disk not in block registry");

        uint64_t off = target->start_lba * (uint64_t)dk->sector_size;
        if (!lc_shell_legacy() && !ls_boot_flag("kurono.klkl=0")) {
            const char* fs = KlklClient::Probe(bd, off);
            const bool ext = fs && fs[0] == 'e' && fs[1] == 'x' && fs[2] == 't';
            BlockDevice* b = BlockDev::Get(bd);
            const bool foreign = b && b->name[0] == 'n' && NVMe::ForeignListed(target->start_lba, 1);
            if (fs && (!ext || foreign)) {
                const bool ntfs = fs[0] == 'n';
                const bool locked = fs[0] == 'b' && fs[1] == 'i';   // said by itself, whatever -t asked
                if (force_type && !locked && !(_seq(force_type, fs) || (ntfs && _seq(force_type, "ntfs"))))
                    return lc_fail(out, mx, "mount", argv[1], "-t does not match what the partition holds");
                if (ext && (OwnLinux::IsChosenLba(target->start_lba))) {
                    // My Linux: read-only while a write-through guest holds it, read-write otherwise
                    // after one question
                    char root[64], why[200];
                    bool rw = false;
                    const char* only_ro = "";
                    const bool may = OwnLinux::FilesMayWrite(target->start_lba, &only_ro);
                    if (!want_ro && may) rw = KlklClient::AllowWrite(target->name);
                    if (!KlklClient::Mount(target->name, fs, root, sizeof(root), why, sizeof(why), rw))
                        return lc_fail(out, mx, "mount", target->name, why);
                    AdminGate::ForgetReadGrants();
                    int p = _sa(out, 0, mx, "mounted ext4: ");
                    p = _sa(out, p, mx, target->name); p = _sa(out, p, mx, " on "); p = _sa(out, p, mx, root);
                    p = _sa(out, p, mx, rw ? " (rw)\n" : " (ro)\n");
                    if (!may) { p = _sa(out, p, mx, "read-only: "); p = _sa(out, p, mx, only_ro); p = _sa(out, p, mx, "\n"); }
                    else if (!rw) p = _sa(out, p, mx, "read-only: nothing on this volume is written\n");
                    else p = _sa(out, p, mx, "read-write: changes are written to the partition itself\n");
                    return p;
                }
                return lc_mount_klkl(target->name, bd, off, fs, out, mx);
            }
        }
        bool ext4 = target->fs_type == INST_FS_EXT4;
        if (!ext4 && !(target->fs_type == INST_FS_FAT32 || target->esp))
            return lc_fail(out, mx, "mount", argv[1], "unrecognised filesystem (not ext4 or fat32)");
        if (force_type && _seq(force_type, "ext4") != ext4)
            return lc_fail(out, mx, "mount", argv[1], ext4 ? "-t fat32 but the partition holds ext4"
                                                          : "-t ext4 but the partition holds fat32");
        return lc_mount_bd(target->name, bd, off, 0, ext4, want_ro, out, mx);
    }

    // mount fat32 [usb|nvme] [start_lba] - attach a real fat volume
    if (argc >= 2) {
        if (force_type && !_seq(force_type, "fat32"))
            return lc_fail(out, mx, "mount", nullptr, "-t ext4 on `mount fat32`");
        if (FAT32::IsMounted())
            return lc_fail(out, mx, "mount", nullptr, "fat32 already mounted (umount first, or the firmware store owns it)");
        const char* dev = (argc >= 3) ? argv[2] : "auto";
        bool try_usb  = _seq(dev, "usb")  || _seq(dev, "auto");
        bool try_nvme = _seq(dev, "nvme") || _seq(dev, "auto");

        if (try_usb) {
            int mdev = USB::MsdFirstDevice();
            if (mdev >= 0) {
                uint64_t lba = 0;
                if (lc_mount_fat_usb(mdev, want_ro, &lba)) {
                    g_fat_backing = LC_FAT_USB;
                    g_fat_part_lba = lba;
                    g_fat_ro = want_ro;
                    _scpy(g_fat_dev, "usb", sizeof(g_fat_dev));
                    int p = lc_mounted(out, mx, "fat32", "usb mass storage", want_ro, lba);
                    _log_runtime_event("mount", "fat32-mounted", "usb mass storage");
                    return _sa(out, p, mx, "\nbrowse with: fls /   fcat /FILE\n");
                }
            }
            if (_seq(dev, "usb"))
                return lc_fail(out, mx, "mount", nullptr, "no fat32 volume on a usb mass-storage device");
        }

        if (try_nvme) {
            // explicit lba wins; otherwise the installer's partition scanner
            // finds the esp / first fat partition.
            uint64_t lba = 0;
            bool have_lba = false;
            if (argc >= 4) { lba = (uint64_t)_atoi(argv[3]); have_lba = true; }
            uint32_t ss = NVMe::GetLBASize(); if (!ss) ss = 512;
            if (!have_lba) {
                Installer::Rescan();
                for (int i = 0; i < Installer::GetPartitionCount(); i++) {
                    InstallerPartitionInfo* part = Installer::GetPartition(i);
                    if (!part || !part->present) continue;
                    if (part->fs_type == INST_FS_FAT32 || part->esp) {
                        lba = part->start_lba;
                        have_lba = true;
                        break;
                    }
                }
            }
            if (have_lba && !want_ro && !lc_shell_legacy() && NVMe::ForeignListed(lba, 1)) want_ro = true;
            if (have_lba &&
                FAT32::Mount(lc_fat_nvme_read, want_ro ? nullptr : lc_fat_nvme_write, nullptr,
                             lba * ss) == 0) {
                g_fat_backing = LC_FAT_NVME;
                g_fat_part_lba = lba;
                g_fat_ro = want_ro;
                _scpy(g_fat_dev, "nvme", sizeof(g_fat_dev));
                int p = lc_mounted(out, mx, "fat32", "nvme", want_ro, lba);
                _log_runtime_event("mount", "fat32-mounted", "nvme partition");
                return _sa(out, p, mx, "\nbrowse with: fls /   fcat /FILE\n");
            }
            return lc_fail(out, mx, "mount", nullptr, "no mountable fat32 volume found. usage: mount fat32 [usb|nvme] [start_lba]");
        }
        return lc_fail(out, mx, "mount", dev, "usage: mount fat32 [usb|nvme] [start_lba]");
    }

    int p = _sa(out, 0, mx, "kvfs on / type kvfs (rw)\n");
    DfCtx c{out, p, mx};
    MountTable::ForEach(lc_mount_cb, &c);
    p = c.p;
    if (Ext4Vol* v = lc_e4_vol()) {
        p = _sa(out, p, mx, g_ext4_dev[0] ? g_ext4_dev : "ext4");
        p = _sa(out, p, mx, g_shell_vol ? " on (els/ecat/cp) type ext4 (" : " on (els/ecat) type ext4 (");
        p = _sa(out, p, mx, v->IsReadOnly() ? "ro)\n" : "rw)\n");
    }
    if (FAT32::IsMounted() && g_fat_backing != LC_FAT_NONE) {
        p = _sa(out, p, mx, g_fat_dev);
        p = _sa(out, p, mx, " on (fls/fcat) type vfat (");
        p = _sa(out, p, mx, g_fat_ro ? "ro)" : "rw)");
        if (g_fat_part_lba) { p = _sa(out, p, mx, " @ lba "); p = _sa64(out, p, mx, g_fat_part_lba); }
        p = _sac(out, p, mx, '\n');
    }
    return p;
}

int LinuxCmds::cmd_umount(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    AdminGate::ForgetReadGrants();
    if (argc > 1 && !lc_shell_legacy()) {
        const char* what = argv[1];
        const bool gone = KlklClient::Umount(what);
        if (gone && !(g_shell_vol && _seq(what, g_ext4_dev))) return _sa(out, 0, mx, "unmounted\n");
    } else if (g_shell_vol) {
        KlklClient::Umount(g_ext4_dev);
    }
    bool have_ext4 = g_shell_vol || Ext4::IsMounted();
    bool have_fat = FAT32::IsMounted() && g_fat_backing != LC_FAT_NONE;
    bool ext4 = have_ext4, fat = !have_ext4 && have_fat;
    // with no operand: the ext4 volume first, then fat32 (boot tests rely on it)
    if (argc > 1) {
        ext4 = have_ext4 && (_seq(argv[1], g_ext4_dev) || _seq(argv[1], "ext4"));
        fat = !ext4 && have_fat && (_seq(argv[1], g_fat_dev) || _seq(argv[1], "fat32") || _seq(argv[1], "vfat"));
        if (!ext4 && !fat)
            return lc_fail(out, mx, "umount", argv[1], "not a volume the shell mounted (see mount)");
    }
    // ext4 first: mount -t ext4 needs an unmount, since a shell mount cannot be
    // released and a second mount would replace it silently.
    if (ext4) {
        if (g_shell_vol) {
            if (g_shell_vol->Unmount(false) == -16) return lc_fail(out, mx, "umount", nullptr, "a file on the volume is still open");
            g_shell_vol = nullptr;
        } else {
            Ext4::Unmount();
            if (Ext4::IsMounted()) return lc_fail(out, mx, "umount", nullptr, "ext4 volume is still mounted");
        }
        g_mnt_bdev = -1;
        g_ext4_dev[0] = 0;
        _log_runtime_event("mount", "ext4-unmounted", nullptr);
        return _sa(out, 0, mx, "ext4 volume unmounted\n");
    }
    if (!fat) return lc_fail(out, mx, "umount", nullptr, "no ext4 or fat32 volume mounted");
    bool synced = g_fat_ro || FAT32::Sync() == 0;
    FAT32::Unmount();
    g_fat_backing = LC_FAT_NONE;
    g_fat_usb_dev = -1;
    g_fat_dev[0] = 0;
    _log_runtime_event("mount", "fat32-unmounted", nullptr);
    if (!synced) return lc_fail(out, mx, "umount", nullptr, "fat32 unmounted, but writing its cache back failed");
    return _sa(out, 0, mx, "fat32 volume unmounted\n");
}

int LinuxCmds::cmd_fls(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (!FAT32::IsMounted() || g_fat_backing == LC_FAT_NONE) {
        return _sa(out, 0, mx, "fls: mount a volume first (mount fat32)\n");
    }
    const char* path = (argc > 1) ? argv[1] : "/";
    int n = FAT32::ListDir(path, out, mx);
    if (n < 0) return _sa(out, 0, mx, "fls: no such directory on the fat volume\n");
    if (n == 0) return _sa(out, 0, mx, "(empty)\n");
    return n;
}

int LinuxCmds::cmd_fcat(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (!FAT32::IsMounted() || g_fat_backing == LC_FAT_NONE) {
        return _sa(out, 0, mx, "fcat: mount a volume first (mount fat32)\n");
    }
    if (argc < 2) return _sa(out, 0, mx, "usage: fcat /PATH/FILE\n");
    int sz = FAT32::GetFileSize(argv[1]);
    if (sz < 0) return _sa(out, 0, mx, "fcat: no such file on the fat volume\n");
    int want = sz < mx - 1 ? sz : mx - 1;
    int n = FAT32::ReadFile(argv[1], out, (uint32_t)want);
    if (n < 0) return _sa(out, 0, mx, "fcat: read error\n");
    out[n] = 0;
    if (n < sz) {
        // note the truncation instead of reporting eof.
        n = _sa(out, n, mx, "\n[fcat: truncated]\n");
    }
    return n;
}

// the ext4 twins of fls/fcat: the mount command already told the user to
// "browse with: els / ecat /FILE", so they must exist. read-only, through the
// same driver the kernel uses (the crash/rescue path).
int LinuxCmds::cmd_els(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    Ext4Vol* v = lc_e4_vol();
    if (!v) return _sa(out, 0, mx, "els: mount an ext4 volume first (mount -t ext4 <part>)\n");
    const char* path = (argc > 1) ? argv[1] : "/";
    static Ext4DirInfo ents[256];
    // the listing is read in pages with ListDir's start offset. One 256-entry listing from 0 would
    // silently truncate a bigger directory, so stop early when the output buffer is full.
    int p = 0, total = 0;
    uint32_t start = 0;
    int n = 0;
    for (;;) {
        n = v->ListDir(path, ents, 256, start);
        if (n < 0) break;
        if (n == 0) break;
        total += n;
        for (int i = 0; i < n && p < mx - 2; i++) {
        bool is_dir = ents[i].file_type == 2;
        out[p++] = is_dir ? 'd' : '-';
        out[p++] = ' ';
        for (int k = 0; ents[i].name[k] && p < mx - 16; k++) out[p++] = ents[i].name[k];
        if (!is_dir) {
            uint32_t v = ents[i].size;
            char d[12]; int dl = 0;
            if (v == 0) d[dl++] = '0';
            while (v && dl < 12) { d[dl++] = (char)('0' + v % 10); v /= 10; }
            if (p < mx - 2) out[p++] = ' ';
            while (dl && p < mx - 1) out[p++] = d[--dl];
        }
            if (p < mx - 1) out[p++] = '\n';
        }
        start += (uint32_t)n;
        if (n < 256 || p >= mx - 2) break;
    }
    if (n < 0 && total == 0) return _sa(out, 0, mx, "els: no such directory on the ext4 volume\n");
    out[p] = 0;
    return p;
}

int LinuxCmds::cmd_ecat(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    Ext4Vol* v = lc_e4_vol();
    if (!v) return _sa(out, 0, mx, "ecat: mount an ext4 volume first (mount -t ext4 <part>)\n");
    if (argc < 2) return _sa(out, 0, mx, "usage: ecat /PATH/FILE\n");
    Ext4Inode in;
    if (v->Stat(argv[1], &in) != 0) return _sa(out, 0, mx, "ecat: no such file on the ext4 volume\n");
    if ((in.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR) return _sa(out, 0, mx, "ecat: is a directory (use els)\n");
    uint64_t sz = in.i_size_lo | ((uint64_t)in.i_size_high << 32);
    int want = (sz < (uint64_t)(mx - 1)) ? (int)sz : mx - 1;
    if (want <= 0) { out[0] = 0; return 0; }
    uint8_t* buf = (uint8_t*)KernelHeap::Alloc((uint32_t)want);
    if (!buf) return _sa(out, 0, mx, "ecat: out of memory\n");
    int n = v->ReadWholeFile(argv[1], buf, (uint32_t)want);
    if (n < 0) { KernelHeap::Free(buf); return _sa(out, 0, mx, "ecat: read error\n"); }
    for (int i = 0; i < n; i++) out[i] = (char)buf[i];
    out[n] = 0;
    KernelHeap::Free(buf);
    if ((uint64_t)n < sz) n = _sa(out, n, mx, "\n[ecat: truncated]\n");
    return n;
}

int LinuxCmds::cmd_dmesg(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    (void)argc;
    (void)argv;
    uint32_t sec = Time::GetTicks() / 1000u;
    char banner[160];
    int bp = _sa(banner, 0, sizeof(banner), "=== live kernel log (serial capture) - uptime ");
    bp = _sau(banner, bp, sizeof(banner), sec);
    bp = _sa(banner, bp, sizeof(banner), " s ===\n");
    // the serial capture is the live log: every flushed line, current up to
    // the call. the mirrored file lags (disklog batches), so prefer the
    // capture and fall back to the file only when the capture is empty.
    uint32_t len = SerialLogger::CaptureLen();
    if (len > 0) {
        int p = 0;
        p = _sa(out, p, mx, banner);
        int hint = mx - p - 2;
        if (hint > 7800) hint = 7800;
        if (hint < 32) return p;
        uint32_t start = (uint32_t)hint >= len ? 0u : len - (uint32_t)hint;
        const char* data = SerialLogger::CaptureData();
        // start on a line boundary so the first line is not a fragment.
        if (start > 0) while (start < len && data[start] != '\n') start++;
        if (start < len) start++;
        for (uint32_t i = start; i < len && p < mx - 1; i++) out[p++] = data[i];
        out[p] = 0;
        return p;
    }
    int hint = mx > 384 ? mx - 256 : 512;
    if (hint > 7800)
        hint = 7800;
    return lc_kvfs_tail_into_out("/kurono/var/log/serial.log", out, mx, hint, banner);
}

// `kos hwreport` text in a heap buffer (caller frees), nullptr when it is busy
static const int LC_HWREPORT_MAX = 64 * 1024;
static char* lc_hwreport() {
    char* rep = (char*)KernelHeap::Alloc(LC_HWREPORT_MAX);
    if (!rep) return nullptr;
    if (HwInfo::Report(rep, LC_HWREPORT_MAX) <= 0) { KernelHeap::Free(rep); return nullptr; }
    return rep;
}

static const char* lc_pci_class(uint32_t cc) {
    switch (cc) {
        case 0x0101: return "IDE interface";
        case 0x0106: return "SATA controller";
        case 0x0108: return "Non-Volatile memory controller";
        case 0x0200: return "Ethernet controller";
        case 0x0280: return "Network controller";
        case 0x0300: return "VGA compatible controller";
        case 0x0380: return "Display controller";
        case 0x0401: return "Multimedia audio controller";
        case 0x0403: return "Audio device";
        case 0x0600: return "Host bridge";
        case 0x0601: return "ISA bridge";
        case 0x0604: return "PCI bridge";
        case 0x0680: return "Bridge";
        case 0x0780: return "Communication controller";
        case 0x0880: return "System peripheral";
        case 0x0C03: return "USB controller";
        case 0x0C05: return "SMBus";
        default:     return nullptr;
    }
}

int LinuxCmds::cmd_lspci(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    char* rep = lc_hwreport();
    if (!rep) return lc_fail(out, mx, "lspci", nullptr, "pci scan busy or out of memory, try again");

    // report lines: pci BB:DD.F VVVV:DDDD sub=SSSS:DDDD class=CCSS claim=X
    int p = 0, pos = 0, n = 0, rl = _slen(rep);
    const char* line = nullptr;
    while (lc_line(rep, rl, &pos, &line, &n)) {
        if (n < 46 || !_starts_with(line, "pci ")) continue;
        uint32_t cc = 0;
        for (int i = 0; i < 4; i++) cc = cc * 16 + (uint32_t)_http_hex(line[42 + i]);
        p = lc_copy(out, p, mx, line + 4, 7);
        p = _sac(out, p, mx, ' ');
        const char* name = lc_pci_class(cc);
        if (name) p = _sa(out, p, mx, name);
        else { p = _sa(out, p, mx, "Class "); p = lc_copy(out, p, mx, line + 42, 4); }
        p = _sa(out, p, mx, ": ");
        p = lc_copy(out, p, mx, line + 12, 9);
        if (n > 53) {
            p = _sa(out, p, mx, " [");
            p = lc_copy(out, p, mx, line + 53, n - 53);
            p = _sac(out, p, mx, ']');
        }
        p = _sac(out, p, mx, '\n');
    }
    KernelHeap::Free(rep);
    return p ? p : _sa(out, 0, mx, "no pci devices found\n");
}

// drivers that found their hardware. all of them are part of the kernel image
static int lc_builtin_drivers(const char** names, int max) {
    int n = 0;
    auto add = [&](bool on, const char* s) { if (on && n < max) names[n++] = s; };
    bool ahci = false;
    for (int i = 0; i < BlockDev::Count(); i++) {
        BlockDevice* d = BlockDev::Get(i);
        if (d && _seq(d->driver, "ahci")) ahci = true;
    }
    add(BGA::IsAvailable(), "bga");
    add(E1000::IsDetected(), "e1000");
    add(Audio::IsAvailable(), "sb16");
    add(HDAudio::IsDetected(), "hda");
    add(NVMe::IsDetected(), "nvme");
    add(ahci, "ahci");
    add(USB::IsDetected(), "xhci");
    add(VirtIOGPU::IsDetected(), "virtio_gpu");
    add(NvidiaGPU::IsDetected(), "nvidia");
    return n;
}

int LinuxCmds::cmd_lsmod(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    int p = _sa(out, 0, mx, "Driver          Kind\n");
    const char* names[16];
    int count = lc_builtin_drivers(names, 16);
    for (int i = 0; i < count; i++) {
        int row = p;
        p = _sa(out, p, mx, names[i]);
        p = _pad(out, p, mx, row, 16);
        p = _sa(out, p, mx, "built in\n");
    }
    // kld containers, from the hardware report's "claim=kld:family"
    char* rep = lc_hwreport();
    if (!rep) return _sa(out, p, mx, "(kld containers not checked: the pci scan is busy)\n");
    int containers = 0;
    for (const char* c = rep; *c; c++) {
        if (!_starts_with(c, "claim=kld:")) continue;
        int row = p;
        for (const char* w = c + 10; *w && *w != '\n'; w++) p = _sac(out, p, mx, *w);
        p = _pad(out, p, mx, row, 16);
        p = _sa(out, p, mx, "kld container\n");
        containers++;
    }
    KernelHeap::Free(rep);
    if (!containers) p = _sa(out, p, mx, "no kld containers running\n");
    return p;
}

int LinuxCmds::cmd_drivers(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    int p = 0;
    p = _sa(out, p, mx, "Driver          Status\n");
    p = _sa(out, p, mx, "  display     : ");
    p = _sa(out, p, mx, DisplayManager::GetBackendName());
    p = _sa(out, p, mx, " ("); p = _sau(out, p, mx, (unsigned)Graphics::GetWidth());
    p = _sac(out, p, mx, 'x'); p = _sau(out, p, mx, (unsigned)Graphics::GetHeight());
    p = _sa(out, p, mx, ")\n");
    p = _sa(out, p, mx, "  net         : e1000 ");
    p = _sa(out, p, mx, E1000::IsDetected() ? (E1000::IsLinkUp() ? "link-up\n" : "link-down\n") : "not present\n");
    p = _sa(out, p, mx, "  tcpip       : ");
    p = _sa(out, p, mx, TCPStack::IsUp() ? "active" : "inactive");
    if (TCPStack::IsUp()) {
        char ipbuf[16]; TCPStack::FormatIP(TCPStack::GetIP(), ipbuf);
        p = _sa(out, p, mx, " ("); p = _sa(out, p, mx, ipbuf); p = _sac(out, p, mx, ')');
    }
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "  audio       : ");
    const char* ab = AudioServer::ActiveBackendName();
    p = _sa(out, p, mx, (ab && ab[0]) ? ab : "no output");
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "  storage     : ");
    for (int i = 0; i < BlockDev::Count(); i++) {
        BlockDevice* d = BlockDev::Get(i);
        if (!d) continue;
        if (i) p = _sa(out, p, mx, ", ");
        p = _sa(out, p, mx, d->name);
        p = _sa(out, p, mx, " (");
        p = _sa(out, p, mx, d->driver);
        p = _sac(out, p, mx, ')');
    }
    p = _sa(out, p, mx, BlockDev::Count() ? "\n" : "no disks\n");
    p = _sa(out, p, mx, "  usb         : ");
    if (USB::IsDetected()) {
        p = _sa(out, p, mx, "xHCI ("); p = _sai(out, p, mx, USB::GetDeviceCount());
        p = _sa(out, p, mx, " devices on "); p = _sai(out, p, mx, USB::GetPortCount());
        p = _sa(out, p, mx, " ports)\n");
    } else { p = _sa(out, p, mx, "no controller\n"); }
    p = _sa(out, p, mx, "  virt        : ");
    if (VMM::IsSupported()) {
        p = _sa(out, p, mx, VMM::GetType() == VIRT_INTEL_VTX ? "VT-x\n" : "AMD-V\n");
    } else { p = _sa(out, p, mx, "none\n"); }
    p = _sa(out, p, mx, "  gpu         : ");
    const GpuProbeResult& gpr = GpuProbe::GetResult();
    int gi = (gpr.primary_idx >= 0 && gpr.primary_idx < gpr.count) ? gpr.primary_idx : 0;
    p = _sa(out, p, mx, gpr.count > 0 ? gpr.gpus[gi].desc : "none found");
    return _sac(out, p, mx, '\n');
}

//  extended driver/hardware introspection commands

// print a size in MiB or GiB. integer only - the kernel is built -mno-sse.
//
static int _sz(char* out, int p, int mx, uint64_t bytes) {
    uint64_t mib = bytes / (1024ull * 1024ull);
    if (mib >= 1024) { p = _sa64(out, p, mx, mib / 1024); p = _sa(out, p, mx, "G"); }
    else             { p = _sa64(out, p, mx, mib);        p = _sa(out, p, mx, "M"); }
    return p;
}

static const char* _fsname(InstallerFsType t) {
    switch (t) {
        case INST_FS_FAT32: return "fat32";
        case INST_FS_EXT4:  return "ext4";
        default:            return "-";
    }
}

// pad to a column so the table lines up without printf width specifiers.
static int _pad(char* out, int p, int mx, int from, int width) {
    for (int i = p - from; i < width && p < mx - 1; i++) out[p++] = ' ';
    return p;
}

int LinuxCmds::cmd_lsblk(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    int p = 0;
    lc_refresh_disks();

    // the partition table comes from the block registry and the gpt or mbr scan.
    if (BlockDev::Count() == 0) {
        return _sa(out, p, mx, "no block devices detected\n");
    }

    p = _sa(out, p, mx, "NAME         SIZE  TYPE  FS      LABEL\n");

    for (int i = 0; i < BlockDev::Count(); i++) {
        BlockDevice* d = BlockDev::Get(i);
        if (!d) continue;
        int row = p;
        p = _sa(out, p, mx, d->name);
        p = _pad(out, p, mx, row, 13);
        p = _sz(out, p, mx, d->capacity_lba * d->sector_size);
        p = _pad(out, p, mx, row, 19);
        p = _sa(out, p, mx, "disk  -       ");
        p = _sa(out, p, mx, d->model[0] ? d->model : "");
        p = _sa(out, p, mx, "\n");

        // partitions belonging to this disk, matched by the installer's disk
        // index rather than by guessing from the name.
        for (int j = 0; j < Installer::GetPartitionCount(); j++) {
            InstallerPartitionInfo* pt = Installer::GetPartition(j);
            if (!pt || !pt->present) continue;
            InstallerDiskInfo* pd = Installer::GetDisk(pt->disk_index);
            if (!pd || !_seq(pd->name, d->name)) continue;

            int prow = p;
            p = _sa(out, p, mx, "|-");
            p = _sa(out, p, mx, pt->name);
            p = _pad(out, p, mx, prow, 13);
            p = _sz(out, p, mx, pt->size_bytes);
            p = _pad(out, p, mx, prow, 19);
            p = _sa(out, p, mx, "part  ");
            int frow = p;
            p = _sa(out, p, mx, _fsname(pt->fs_type));
            p = _pad(out, p, mx, frow, 8);
            p = _sa(out, p, mx, pt->label[0] ? pt->label : "-");
            if (pt->esp) p = _sa(out, p, mx, "  [ESP]");
            p = _sa(out, p, mx, "\n");
        }
    }
    return p;
}

// blkid - per-partition identity. the type guid is what actually distinguishes
// an esp from a linux root, so print it rather than guessing from the label.
//
int LinuxCmds::cmd_blkid(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    int p = 0;
    lc_refresh_disks();
    if (Installer::GetPartitionCount() == 0) {
        return _sa(out, p, mx, "no partitions found (run `lsblk` first, or no disks attached)\n");
    }
    for (int j = 0; j < Installer::GetPartitionCount(); j++) {
        InstallerPartitionInfo* pt = Installer::GetPartition(j);
        if (!pt || !pt->present) continue;
        p = _sa(out, p, mx, "/dev/");
        p = _sa(out, p, mx, pt->name);
        p = _sa(out, p, mx, ": TYPE=\"");
        p = _sa(out, p, mx, _fsname(pt->fs_type));
        p = _sa(out, p, mx, "\"");
        if (pt->label[0]) {
            p = _sa(out, p, mx, " LABEL=\"");
            p = _sa(out, p, mx, pt->label);
            p = _sa(out, p, mx, "\"");
        }
        p = _sa(out, p, mx, " SCHEME=");
        p = _sa(out, p, mx, pt->scheme == INST_SCHEME_GPT ? "gpt" : "mbr");
        if (pt->scheme == INST_SCHEME_GPT) {
            p = _sa(out, p, mx, " PARTTYPE=");
            static const char* hex = "0123456789abcdef";
            for (int b = 0; b < 16 && p < mx - 3; b++) {
                out[p++] = hex[(pt->type_guid[b] >> 4) & 0xF];
                out[p++] = hex[pt->type_guid[b] & 0xF];
            }
        } else {
            p = _sa(out, p, mx, " MBRTYPE=0x");
            static const char* hex2 = "0123456789abcdef";
            if (p < mx - 3) { out[p++] = hex2[(pt->mbr_type >> 4) & 0xF]; out[p++] = hex2[pt->mbr_type & 0xF]; }
        }
        if (pt->esp) p = _sa(out, p, mx, " ESP");
        p = _sa(out, p, mx, "\n");
    }
    return p;
}

int LinuxCmds::cmd_lsusb(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    if (!USB::IsDetected()) return _sa(out, 0, mx, "no usb controller\n");
    int p = 0;
    int devs = USB::GetDeviceCount();
    for (int i = 0; i < devs; i++) {
        const USBDeviceInfo* dev = USB::GetDevice(i);
        if (!dev || !dev->connected) continue;
        p = _sa(out, p, mx, "Port ");
        p = _sai(out, p, mx, dev->port);
        p = _sa(out, p, mx, " Slot ");
        p = _sai(out, p, mx, dev->slot);
        p = _sa(out, p, mx, ": ID ");
        p = _sah(out, p, mx, dev->vendor_id);
        p = _sac(out, p, mx, ':');
        p = _sah(out, p, mx, dev->product_id);
        p = _sac(out, p, mx, ' ');
        if (dev->manufacturer[0]) { p = _sa(out, p, mx, dev->manufacturer); p = _sac(out, p, mx, ' '); }
        if (dev->product[0]) { p = _sa(out, p, mx, dev->product); p = _sac(out, p, mx, ' '); }
        p = _sac(out, p, mx, '(');
        p = _sa(out, p, mx, USB::SpeedName(dev->speed));
        p = _sa(out, p, mx, ")\n");
    }
    return p ? p : _sa(out, 0, mx, "no usb devices\n");
}

static void lc_cpuid(uint32_t leaf, uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d) {
    __asm__ __volatile__("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(0));
}

int LinuxCmds::cmd_lscpu(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    CpuInfo cpu = CPUDetect::GetInfo();
    int p = 0;
    auto label = [&](const char* k) {
        int row = p;
        p = _sa(out, p, mx, k);
        p = _pad(out, p, mx, row, 22);
    };
    auto text = [&](const char* k, const char* v) { label(k); p = _sa(out, p, mx, v); p = _sac(out, p, mx, '\n'); };
    auto num = [&](const char* k, uint32_t v) { label(k); p = _sau(out, p, mx, v); p = _sac(out, p, mx, '\n'); };

    text("Architecture:", "x86_64");
    num("CPU(s):", SMP::CpuCount());
    num("Online CPU(s):", SMP::OnlineCount());
    text("Vendor ID:", cpu.vendor_string);
    const char* brand = cpu.brand_string;
    while (*brand == ' ') brand++;
    if (*brand) text("Model name:", brand);
    num("CPU family:", (uint32_t)cpu.family);
    num("Model:", (uint32_t)cpu.model);
    num("Stepping:", (uint32_t)cpu.stepping);
    if (cpu.topology.threads_per_core > 0) num("Thread(s) per core:", (uint32_t)cpu.topology.threads_per_core);
    if (cpu.frequency.base_mhz > 0) num("Base MHz:", (uint32_t)cpu.frequency.base_mhz);
    if (cpu.frequency.max_mhz > 0) num("Max MHz:", (uint32_t)cpu.frequency.max_mhz);
    for (int i = 0; i < cpu.num_caches && i < 8; i++) {
        const CpuCacheInfo& c = cpu.cache[i];
        if (c.size_kb <= 0) continue;
        char k[16];
        int q = _sa(k, 0, sizeof(k), "L");
        q = _sai(k, q, sizeof(k), c.level);
        _sa(k, q, sizeof(k), c.type == 1 ? "d cache:" : c.type == 2 ? "i cache:" : " cache:");
        label(k);
        p = _sai(out, p, mx, c.size_kb);
        p = _sa(out, p, mx, " KiB\n");
    }
    uint32_t a = 0, b = 0, c = 0, d = 0;
    bool vmx = (cpu.features_ecx >> 5) & 1, svm = false;
    lc_cpuid(0x80000000u, &a, &b, &c, &d);
    if (a >= 0x80000001u) { lc_cpuid(0x80000001u, &a, &b, &c, &d); svm = (c >> 2) & 1; }
    text("Virtualization:", vmx ? "VT-x" : svm ? "AMD-V" : "not offered by this cpu");
    if (cpu.is_hypervisor) {
        lc_cpuid(0x40000000u, &a, &b, &c, &d);
        uint32_t id[4] = { b, c, d, 0 };
        text("Hypervisor vendor:", (const char*)id);
    }
    label("Flags:");
    struct { bool on; const char* n; } f[] = {
        { CPUDetect::HasTSC(), "tsc" }, { CPUDetect::HasMSR(), "msr" }, { CPUDetect::HasAPIC(), "apic" },
        { CPUDetect::HasX2APIC(), "x2apic" }, { CPUDetect::HasMMX(), "mmx" }, { CPUDetect::HasSSE(), "sse" },
        { CPUDetect::HasSSE2(), "sse2" }, { CPUDetect::HasSSE3(), "pni" }, { CPUDetect::HasSSSE3(), "ssse3" },
        { CPUDetect::HasSSE41(), "sse4_1" }, { CPUDetect::HasSSE42(), "sse4_2" }, { CPUDetect::HasAES(), "aes" },
        { CPUDetect::HasFMA(), "fma" }, { CPUDetect::HasXSAVE(), "xsave" }, { CPUDetect::HasAVX(), "avx" },
        { CPUDetect::HasAVX2(), "avx2" }, { CPUDetect::HasAVX512(), "avx512f" }, { CPUDetect::HasRDRAND(), "rdrand" },
        { CPUDetect::HasRDSEED(), "rdseed" }, { CPUDetect::HasNX(), "nx" }, { CPUDetect::HasLongMode(), "lm" },
        { CPUDetect::Has1GBPages(), "pdpe1gb" }, { CPUDetect::HasHyperThreading(), "ht" },
        { CPUDetect::HasSMEP(), "smep" }, { CPUDetect::HasUMIP(), "umip" },
        { CPUDetect::HasCLFLUSHOPT(), "clflushopt" }, { CPUDetect::HasCLWB(), "clwb" },
        { vmx, "vmx" }, { svm, "svm" },
    };
    bool first = true;
    for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
        if (!f[i].on) continue;
        if (!first) p = _sac(out, p, mx, ' ');
        p = _sa(out, p, mx, f[i].n);
        first = false;
    }
    return _sac(out, p, mx, '\n');
}

// kurono has no loadable .ko files. say so, and whether the name is built in
static int lc_no_modules(const char* cmd, const char* mod, char* out, int mx) {
    const char* names[16];
    int count = lc_builtin_drivers(names, 16);
    bool built = false;
    for (int i = 0; i < count; i++) if (_seq(names[i], mod)) built = true;
    return lc_fail(out, mx, cmd, mod, built
        ? "built into the kernel, it cannot be loaded or unloaded"
        : "kurono loads no .ko modules (drivers are built in or run as kld containers, see lsmod)");
}

int LinuxCmds::cmd_modprobe(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _sa(out, 0, mx, "Usage: modprobe <module>\n");
    return lc_no_modules("modprobe", argv[argc - 1], out, mx);
}

int LinuxCmds::cmd_modinfo(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _sa(out, 0, mx, "Usage: modinfo <module>\n");
    return lc_no_modules("modinfo", argv[argc - 1], out, mx);
}

int LinuxCmds::cmd_insmod(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _sa(out, 0, mx, "Usage: insmod <module.ko>\n");
    return lc_no_modules("insmod", argv[1], out, mx);
}

int LinuxCmds::cmd_rmmod(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _sa(out, 0, mx, "Usage: rmmod <module>\n");
    return lc_no_modules("rmmod", argv[argc - 1], out, mx);
}

// smbios, read from the firmware's own tables: the efi configuration table on an
// efi boot, else the legacy 0xF0000 window. read only.
static const uint8_t* lc_phys(uint64_t pa, uint64_t len) {
    if (!pa || pa + len < pa || pa + len > PMM::IDENTITY_CEIL_BYTES) return nullptr;
    return (const uint8_t*)PMM::PhysToVirt(pa);
}
static uint16_t lc_le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t lc_le32(const uint8_t* p) { return (uint32_t)lc_le16(p) | ((uint32_t)lc_le16(p + 2) << 16); }
static uint64_t lc_le64(const uint8_t* p) { return (uint64_t)lc_le32(p) | ((uint64_t)lc_le32(p + 4) << 32); }

// an entry point: anchor and checksum must hold before anything is believed
static bool lc_smbios_entry(const uint8_t* e, uint64_t* table, uint32_t* len, int* major, int* minor) {
    if (!e) return false;
    bool v3 = e[0] == '_' && e[1] == 'S' && e[2] == 'M' && e[3] == '3' && e[4] == '_';
    bool v2 = e[0] == '_' && e[1] == 'S' && e[2] == 'M' && e[3] == '_';
    if (!v3 && !v2) return false;
    int n = v3 ? e[6] : e[5];
    if (n < (v3 ? 0x18 : 0x1E) || n > 64) return false;
    uint8_t sum = 0;
    for (int i = 0; i < n; i++) sum = (uint8_t)(sum + e[i]);
    if (sum) return false;
    if (v3) { *major = e[7]; *minor = e[8]; *len = lc_le32(e + 0x0C); *table = lc_le64(e + 0x10); }
    else    { *major = e[6]; *minor = e[7]; *len = lc_le16(e + 0x16); *table = lc_le32(e + 0x18); }
    return *len >= 4 && *len <= (1u << 20);
}

static bool lc_smbios_find(uint64_t* table, uint32_t* len, int* major, int* minor) {
    static const uint8_t guid3[16] = { 0x44,0x15,0xfd,0xf2,0x94,0x97,0x2c,0x4a,0x99,0x2e,0xe5,0xbb,0xcf,0x20,0xe3,0x94 };
    static const uint8_t guid2[16] = { 0x31,0x2d,0x9d,0xeb,0x88,0x2d,0xd3,0x11,0x9a,0x16,0x00,0x90,0x27,0x3f,0xc1,0x4d };
    if (BootAcpi::IsEfiBoot()) {
        const uint8_t* st = lc_phys(BootAcpi::SystemTable(), 0x78);
        if (st && lc_le64(st) == 0x5453595320494249ull) {   // "IBI SYST"
            uint64_t n = lc_le64(st + 0x68);
            const uint8_t* cfg = n < 256 ? lc_phys(lc_le64(st + 0x70), n * 24) : nullptr;
            for (int want = 0; want < 2 && cfg; want++) {
                const uint8_t* guid = want ? guid2 : guid3;
                for (uint64_t i = 0; i < n; i++) {
                    int k = 0;
                    while (k < 16 && cfg[i * 24 + k] == guid[k]) k++;
                    if (k == 16 && lc_smbios_entry(lc_phys(lc_le64(cfg + i * 24 + 16), 64), table, len, major, minor))
                        return true;
                }
            }
        }
    }
    for (uint64_t a = 0xF0000; a < 0x100000; a += 16)
        if (lc_smbios_entry(lc_phys(a, 64), table, len, major, minor)) return true;
    return false;
}

int LinuxCmds::cmd_dmidecode(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    uint64_t taddr = 0; uint32_t tlen = 0; int major = 0, minor = 0;
    const uint8_t* t = nullptr;
    if (lc_smbios_find(&taddr, &tlen, &major, &minor)) t = lc_phys(taddr, tlen);
    if (!t) {
        CpuInfo cpu = CPUDetect::GetInfo();
        MemAcct::SysMem m;
        MemAcct::QuerySystem(&m);
        int p = _sa(out, 0, mx, "no smbios tables found: bios, board and memory module details are not available\n");
        p = _sa(out, p, mx, "processor: "); p = _sa(out, p, mx, cpu.brand_string[0] ? cpu.brand_string : cpu.vendor_string);
        p = _sa(out, p, mx, "\nmemory:    "); p = _sa64(out, p, mx, m.installed_kb / 1024);
        KuronoShell::SetExitStatus(1);
        return _sa(out, p, mx, " MB\n");
    }

    int p = _sa(out, 0, mx, "SMBIOS ");
    p = _sai(out, p, mx, major);
    p = _sac(out, p, mx, '.');
    p = _sai(out, p, mx, minor);
    p = _sac(out, p, mx, '\n');

    uint32_t at = 0;
    while (at + 4 <= tlen && p < mx - 200) {
        const uint8_t* s = t + at;
        uint8_t type = s[0], len = s[1];
        if (len < 4 || at + len > tlen || type == 127) break;
        // the string set follows the formatted area and ends with two nuls
        uint32_t end = at + len;
        while (end + 1 < tlen && (t[end] || t[end + 1])) end++;
        auto str = [&](const char* k, int off) {
            if (off >= len || !s[off]) return;
            uint32_t q = at + len;
            for (int i = 1; i < s[off] && q < end; i++) { while (q < end && t[q]) q++; q++; }
            if (q >= end || !t[q]) return;
            p = _sa(out, p, mx, "  ");
            p = _sa(out, p, mx, k);
            p = _sa(out, p, mx, ": ");
            for (; q < end && t[q]; q++) p = _sac(out, p, mx, (t[q] >= 32 && t[q] < 127) ? (char)t[q] : '.');
            p = _sac(out, p, mx, '\n');
        };
        auto num = [&](const char* k, uint32_t v, const char* unit) {
            p = _sa(out, p, mx, "  ");
            p = _sa(out, p, mx, k);
            p = _sa(out, p, mx, ": ");
            p = _sau(out, p, mx, v);
            p = _sa(out, p, mx, unit);
            p = _sac(out, p, mx, '\n');
        };
        if (type == 0) {
            p = _sa(out, p, mx, "BIOS Information\n");
            str("Vendor", 4); str("Version", 5); str("Date", 8);
        } else if (type == 1 || type == 2) {
            p = _sa(out, p, mx, type == 1 ? "System Information\n" : "Base Board Information\n");
            str("Manufacturer", 4); str("Product", 5); str("Version", 6);
        } else if (type == 4) {
            p = _sa(out, p, mx, "Processor Information\n");
            str("Socket", 4); str("Manufacturer", 7); str("Version", 0x10);
            if (len >= 0x18 && lc_le16(s + 0x16)) num("Current Speed", lc_le16(s + 0x16), " MHz");
            if (len > 0x25) {
                if (s[0x23] && s[0x23] != 0xFF) num("Core Count", s[0x23], "");
                if (s[0x25] && s[0x25] != 0xFF) num("Thread Count", s[0x25], "");
            }
        } else if (type == 17 && len >= 0x15) {
            uint32_t size = lc_le16(s + 0x0C);
            if (size && size != 0xFFFF) {   // 0 = empty slot
                uint32_t mb = (size & 0x8000) ? (size & 0x7FFF) / 1024 : size;
                if (size == 0x7FFF && len >= 0x20) mb = lc_le32(s + 0x1C) & 0x7FFFFFFFu;
                p = _sa(out, p, mx, "Memory Device\n");
                str("Locator", 0x10);
                num("Size", mb, " MB");
                if (len >= 0x17 && lc_le16(s + 0x15)) num("Speed", lc_le16(s + 0x15), " MT/s");
                str("Manufacturer", 0x17);
            }
        }
        at = end + 2;
    }
    return p;
}

int LinuxCmds::cmd_hwinfo(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    int p = 0;
    CpuInfo cpu = CPUDetect::GetInfo();
    const char* cpu_brand = cpu.brand_string[0] ? cpu.brand_string : CPUDetect::GetVendorName();
    int cpu_cores = cpu.topology.physical_cores > 0 ? cpu.topology.physical_cores : CPUDetect::GetCoreCount();
    int cpu_threads = cpu.topology.logical_cores > 0 ? cpu.topology.logical_cores : CPUDetect::GetThreadCount();
    const GpuProbeResult& gpr = GpuProbe::GetResult();
    const char* gpu_desc = "No GPU detected";
    LinuxDriver* wifi_drv = _find_wifi_driver();
    LinuxDriver* bt_drv = _find_bt_driver();
    if (gpr.count > 0) {
        if (gpr.primary_idx >= 0 && gpr.primary_idx < gpr.count) gpu_desc = gpr.gpus[gpr.primary_idx].desc;
        else gpu_desc = gpr.gpus[0].desc;
    }
    p = _sa(out, p, mx, "\n  \033[1mHardware\033[0m\n\n");
    p = _sa(out, p, mx, "CPU:       ");
    p = _sa(out, p, mx, cpu_brand);
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "  Cores:   ");
    p = _sai(out, p, mx, cpu_cores);
    p = _sa(out, p, mx, "  Threads: ");
    p = _sai(out, p, mx, cpu_threads);
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "  Base:    ");
    if (cpu.frequency.base_mhz > 0) p = _sai(out, p, mx, cpu.frequency.base_mhz);
    else p = _sa(out, p, mx, "unknown");
    p = _sa(out, p, mx, " MHz\n");
    p = _sa(out, p, mx, "  Virt:    ");
    p = _sa(out, p, mx, VMM::IsSupported() ? (VMM::GetType() == VIRT_INTEL_VTX ? "VT-x" : "AMD-V") : "none");
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "\nDisplay:\n");
    p = _sa(out, p, mx, "  Backend: ");
    p = _sa(out, p, mx, DisplayManager::GetBackendName());
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "  GPU:     ");
    p = _sa(out, p, mx, gpu_desc);
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "  Res:     ");
    p = _sau(out, p, mx, (unsigned)Graphics::GetWidth());
    p = _sac(out, p, mx, 'x');
    p = _sau(out, p, mx, (unsigned)Graphics::GetHeight());
    p = _sa(out, p, mx, " @ ");
    p = _sau(out, p, mx, (unsigned)Graphics::GetBpp());
    p = _sa(out, p, mx, "bpp\n");
    if (NvidiaGPU::IsDetected()) {
        const NvidiaGPUInfo& gi = NvidiaGPU::GetInfo();
        p = _sa(out, p, mx, "  dGPU:    NVIDIA ");
        p = _sa(out, p, mx, gi.name);
        p = _sa(out, p, mx, " (");
        p = _sau(out, p, mx, gi.vram_mb);
        p = _sa(out, p, mx, " MB VRAM)\n");
    } else if (AmdGPU::IsAvailable()) {
        const AmdGPUInfo& amd = AmdGPU::GetInfo();
        p = _sa(out, p, mx, "  GPU drv: AMD ");
        p = _sa(out, p, mx, AmdGPU::GetArchName());
        p = _sa(out, p, mx, " (");
        p = _sa64(out, p, mx, amd.vram_size / (1024 * 1024));
        p = _sa(out, p, mx, " MB VRAM)\n");
    } else if (IntelGPU::IsDetected()) {
        p = _sa(out, p, mx, "  GPU drv: Intel ");
        p = _sa(out, p, mx, IntelGPU::GetGenName());
        p = _sac(out, p, mx, '\n');
    }
    p = _sa(out, p, mx, "\nNetwork:\n");
    p = _sa(out, p, mx, "  NIC:     ");
    p = _sa(out, p, mx, E1000::IsDetected() ? (E1000::IsLinkUp() ? "Intel e1000 link-up" : "Intel e1000 link-down")
                                            : "no e1000 (see lspci)");
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "  WiFi:    ");
    p = _sa(out, p, mx, wifi_drv ? "metadata-bound" : "not bound");
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "  WiFiDrv: ");
    p = _sa(out, p, mx, wifi_drv ? (wifi_drv->description[0] ? wifi_drv->description : wifi_drv->name) : "none");
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "  BT:      ");
    p = _sa(out, p, mx, bt_drv ? (bt_drv->description[0] ? bt_drv->description : bt_drv->name) : "no metadata");
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "\nAudio:\n");
    p = _sa(out, p, mx, "  Output:  ");
    const char* ab = AudioServer::ActiveBackendName();
    p = _sa(out, p, mx, (ab && ab[0]) ? ab : "none");
    p = _sac(out, p, mx, '\n');
    if (HDAudio::IsDetected()) {
        p = _sa(out, p, mx, "  HDA:     ");
        p = _sai(out, p, mx, HDAudio::GetCodecCount());
        p = _sa(out, p, mx, " codec(s)\n");
    }
    p = _sa(out, p, mx, "\nStorage:\n");
    for (int i = 0; i < BlockDev::Count(); i++) {
        BlockDevice* d = BlockDev::Get(i);
        if (!d) continue;
        p = _sa(out, p, mx, "  ");
        p = _sa(out, p, mx, d->name);
        p = _sa(out, p, mx, "  ");
        p = _sz(out, p, mx, d->capacity_lba * d->sector_size);
        p = _sa(out, p, mx, "  ");
        p = _sa(out, p, mx, d->driver);
        p = _sa(out, p, mx, "  ");
        p = _sa(out, p, mx, d->model);
        p = _sac(out, p, mx, '\n');
    }
    if (!BlockDev::Count()) p = _sa(out, p, mx, "  no disks\n");
    p = _sa(out, p, mx, "\nVirtualization:\n");
    p = _sa(out, p, mx, "  Hypervisor: ");
    p = _sa(out, p, mx, Hypervisor::IsAvailable() ? "available" : "not available");
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "  VM State:   ");
    switch (Hypervisor::GetState()) {
        case VM_STATE_UNINITIALIZED: p = _sa(out, p, mx, "uninitialized"); break;
        case VM_STATE_CREATED:       p = _sa(out, p, mx, "created"); break;
        case VM_STATE_RUNNING:       p = _sa(out, p, mx, "running"); break;
        case VM_STATE_HALTED:        p = _sa(out, p, mx, "halted"); break;
        default:                     p = _sa(out, p, mx, "other"); break;
    }
    p = _sac(out, p, mx, '\n');
    return p;
}

// uid of the linux process behind a pid; kernel tasks have none
static int lc_uid_of(uint32_t pid) {
    for (int i = 0; i < LINUX_MAX_PROCS; i++) {
        LinuxProcess* lp = LinuxSyscall::GetProcess(i);
        if (lp && lp->active && lp->pid == pid) return (int)lp->uid;
    }
    return -1;
}

// real top: samples the per-pid busy milliseconds over a short window, so the
// %CPU column is the share of one cpu the process actually used, and RES comes
// from the page tables.
int LinuxCmds::cmd_top(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    SchedulerProcessSnapshot a[64], b[64];
    int na = Scheduler::GetProcessSnapshot(a, 64);
    uint32_t ncpu = SMP::CpuCount(); if (ncpu < 1) ncpu = 1; if (ncpu > (uint32_t)HAL_CPU_SLOTS) ncpu = HAL_CPU_SLOTS;
    uint64_t busy0 = 0;
    for (uint32_t c = 0; c < ncpu; c++) busy0 += g_cpu_busy_ticks[c];
    uint32_t t0 = Timer::GetRealMs();
    Scheduler::SleepMs(200);
    uint32_t t1 = Timer::GetRealMs();
    uint64_t busy1 = 0;
    for (uint32_t c = 0; c < ncpu; c++) busy1 += g_cpu_busy_ticks[c];
    int nb = Scheduler::GetProcessSnapshot(b, 64);
    uint32_t elapsed = (t1 > t0) ? (t1 - t0) : 1;
    int overall = (int)(((busy1 - busy0) * 100ull) / ((uint64_t)elapsed * ncpu));
    if (overall > 100) overall = 100;

    int p = 0;
    p = _sa(out, p, mx, "top - up ");
    p = _sau(out, p, mx, (uint32_t)(Timer::GetRealMs64() / 1000ull));
    p = _sa(out, p, mx, "s, ");
    p = _sai(out, p, mx, ncpu);
    p = _sa(out, p, mx, " cpus, load ");
    p = _sai(out, p, mx, overall);
    p = _sa(out, p, mx, "%\nTasks: ");
    p = _sai(out, p, mx, Scheduler::GetProcessCount());
    p = _sa(out, p, mx, " total\n");
    p = _sa(out, p, mx, "  PID USER      S  %CPU    RES   COMMAND\n");

    int order[64], on = 0;
    for (int i = 0; i < nb; i++) {
        if (b[i].pid == 0 || (b[i].flags & PROCESS_FLAG_THREAD)) continue;
        uint64_t prev = b[i].cpu_ticks_total;
        for (int j = 0; j < na; j++) if (a[j].pid == b[i].pid) { prev = a[j].cpu_ticks_total; break; }
        int pct = (int)(((b[i].cpu_ticks_total >= prev ? b[i].cpu_ticks_total - prev : 0) * 100ull) / elapsed);
        if (pct > 100) pct = 100;
        int at = on;
        while (at > 0) {
            const SchedulerProcessSnapshot& q = b[order[at - 1]];
            uint64_t qp = q.cpu_ticks_total;
            for (int j = 0; j < na; j++) if (a[j].pid == q.pid) { qp = a[j].cpu_ticks_total; break; }
            int qpct = (int)(((q.cpu_ticks_total >= qp ? q.cpu_ticks_total - qp : 0) * 100ull) / elapsed);
            if (qpct >= pct) break;
            order[at] = order[at - 1]; at--;
        }
        order[at] = i;
        on++;
        if (on >= 64) break;
    }
    for (int k = 0; k < on && k < 16; k++) {
        const SchedulerProcessSnapshot& s = b[order[k]];
        uint64_t prev = s.cpu_ticks_total;
        for (int j = 0; j < na; j++) if (a[j].pid == s.pid) { prev = a[j].cpu_ticks_total; break; }
        int pct = (int)(((s.cpu_ticks_total >= prev ? s.cpu_ticks_total - prev : 0) * 100ull) / elapsed);
        if (pct > 100) pct = 100;
        uint32_t rss_kb = s.memory_kb;
        if ((s.flags & PROCESS_FLAG_USER) && s.address_space) {
            MemAcct::SpaceMem sm;
            if (MemAcct::QuerySpace(s.address_space, 900u, &sm, false)) rss_kb = (uint32_t)sm.rss_kb;
        }
        p = _sa(out, p, mx, "  ");
        p = _sai(out, p, mx, (int)s.pid);
        for (int z = (s.pid < 10 ? 4 : (s.pid < 100 ? 3 : (s.pid < 1000 ? 2 : 1))); z > 0; z--) p = _sac(out, p, mx, ' ');
        {
            int uid = lc_uid_of(s.pid);
            int row = p;
            if (uid < 0) p = _sa(out, p, mx, "kernel");
            else if (uid == 0) p = _sa(out, p, mx, "root");
            else p = _sai(out, p, mx, uid);
            p = _pad(out, p, mx, row, 11);
        }
        p = _sac(out, p, mx, (s.state == Process_Running || s.state == Process_Ready) ? 'R' : 'S');
        p = _sa(out, p, mx, "  ");
        if (pct < 10) p = _sac(out, p, mx, ' ');
        p = _sai(out, p, mx, pct);
        p = _sa(out, p, mx, "% ");
        for (int z = (rss_kb < 10 ? 6 : (rss_kb < 100 ? 5 : (rss_kb < 1000 ? 4 : (rss_kb < 10000 ? 3 : 2)))); z > 0; z--) p = _sac(out, p, mx, ' ');
        p = _sau(out, p, mx, rss_kb);
        p = _sa(out, p, mx, "K  ");
        p = _sa(out, p, mx, s.name[0] ? s.name : "process");
        p = _sac(out, p, mx, '\n');
        if (p > mx - 160) break;
    }
    return p;
}

int LinuxCmds::cmd_ip(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    int p = 0;
    const char* sub = (argc > 1) ? argv[1] : "addr";
    char ipbuf[16], maskbuf[16], gwbuf[16];
    if (TCPStack::IsUp()) {
        TCPStack::FormatIP(TCPStack::GetIP(), ipbuf);
        TCPStack::FormatIP(TCPStack::GetSubnetMask(), maskbuf);
        TCPStack::FormatIP(TCPStack::GetGateway(), gwbuf);
    }
    const bool have = TCPStack::IsUp();
    const char* link = (E1000::IsDetected() && E1000::IsLinkUp()) ? "UP" : "DOWN";
    int bits = 0;
    if (have) for (uint32_t m = TCPStack::GetSubnetMask(); m; m >>= 1) bits += (int)(m & 1u);
    if (_seq(sub, "addr") || _seq(sub, "a")) {
        p = _sa(out, p, mx, "1: lo: <LOOPBACK,UP,LOWER_UP> mtu 65536 state UNKNOWN\n");
        p = _sa(out, p, mx, "    inet 127.0.0.1/8 scope host lo\n");
        p = _sa(out, p, mx, "2: eth0: mtu 1500 state ");
        p = _sa(out, p, mx, link);
        p = _sac(out, p, mx, '\n');
        if (have) {
            const uint8_t* mac = TCPStack::GetMAC();
            p = _sa(out, p, mx, "    link/ether ");
            for (int i=0;i<6;i++) { if(i) p=_sac(out,p,mx,':'); p=_sah(out,p,mx,mac[i],2); }
            p = _sa(out, p, mx, " brd ff:ff:ff:ff:ff:ff\n");
            p = _sa(out, p, mx, "    inet "); p = _sa(out, p, mx, ipbuf);
            p = _sac(out, p, mx, '/'); p = _sai(out, p, mx, bits);
            p = _sa(out, p, mx, " scope global eth0\n");
        } else {
            p = _sa(out, p, mx, "    no address: the tcp/ip stack is down\n");
        }
    } else if (_seq(sub, "route") || _seq(sub, "r")) {
        if (have) {
            p = _sa(out, p, mx, "default via "); p = _sa(out, p, mx, gwbuf);
            p = _sa(out, p, mx, " dev eth0\n");
        } else {
            p = _sa(out, p, mx, "no routes: the tcp/ip stack is down\n");
        }
    } else if (_seq(sub, "link") || _seq(sub, "l")) {
        p = _sa(out, p, mx, "1: lo: <LOOPBACK,UP,LOWER_UP> mtu 65536 state UNKNOWN mode DEFAULT\n");
        p = _sa(out, p, mx, "    link/loopback 00:00:00:00:00:00 brd 00:00:00:00:00:00\n");
        p = _sa(out, p, mx, "2: eth0: mtu 1500 state ");
        p = _sa(out, p, mx, link);
        p = _sac(out, p, mx, '\n');
        if (have) {
            const uint8_t* mac = TCPStack::GetMAC();
            p = _sa(out, p, mx, "    link/ether ");
            for (int i=0;i<6;i++) { if(i) p=_sac(out,p,mx,':'); p=_sah(out,p,mx,mac[i],2); }
            p = _sa(out, p, mx, " brd ff:ff:ff:ff:ff:ff\n");
        }
    } else if (_seq(sub, "stats")) {
        if (TCPStack::IsUp()) {
            const NetStats& st = TCPStack::GetStats();
            p = _sa(out, p, mx, "RX: packets="); p = _sau(out, p, mx, st.packets_rx);
            p = _sa(out, p, mx, " bytes="); p = _sau(out, p, mx, st.bytes_rx);
            p = _sa(out, p, mx, " errors="); p = _sau(out, p, mx, st.errors_rx); p = _sac(out, p, mx, '\n');
            p = _sa(out, p, mx, "TX: packets="); p = _sau(out, p, mx, st.packets_tx);
            p = _sa(out, p, mx, " bytes="); p = _sau(out, p, mx, st.bytes_tx);
            p = _sa(out, p, mx, " errors="); p = _sau(out, p, mx, st.errors_tx); p = _sac(out, p, mx, '\n');
        } else {
            p = _sa(out, p, mx, "no counters: the tcp/ip stack is down\n");
        }
    } else {
        p = _sa(out, p, mx, "Usage: ip {addr|route|link|stats}\n");
    }
    return p;
}

int LinuxCmds::cmd_ss(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    if (!TCPStack::IsUp()) return _sa(out, 0, mx, "tcp/ip stack not initialized\n");
    const NetStats& st = TCPStack::GetStats();
    int p = _sa(out, 0, mx, "the socket list is not available, only traffic counters\n");
    p = _sa(out, p, mx, "sockets in use: "); p = _sau(out, p, mx, (uint32_t)TCPStack::SocketsInUse()); p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "tcp segments:  "); p = _sau(out, p, mx, st.tcp_rx);
    p = _sa(out, p, mx, " rx, "); p = _sau(out, p, mx, st.tcp_tx);
    p = _sa(out, p, mx, " tx\nudp datagrams: "); p = _sau(out, p, mx, st.udp_rx);
    p = _sa(out, p, mx, " rx, "); p = _sau(out, p, mx, st.udp_tx);
    p = _sa(out, p, mx, " tx\narp:           "); p = _sau(out, p, mx, st.arp_requests);
    p = _sa(out, p, mx, " requests, "); p = _sau(out, p, mx, st.arp_replies);
    p = _sa(out, p, mx, " replies\nicmp:          "); p = _sau(out, p, mx, st.icmp_rx);
    p = _sa(out, p, mx, " rx, "); p = _sau(out, p, mx, st.icmp_tx);
    p = _sa(out, p, mx, " tx\ndropped:       "); p = _sau(out, p, mx, st.dropped);
    return _sac(out, p, mx, '\n');
}

// network commands.

int LinuxCmds::cmd_ifconfig(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    int p = 0;
    char ipbuf[16], maskbuf[16];
    p = _sa(out, p, mx, "eth0: ");
    p = _sa(out, p, mx, !E1000::IsDetected() ? "no e1000 adapter" : E1000::IsLinkUp() ? "link up" : "link down");
    p = _sa(out, p, mx, "  mtu 1500\n");
    if (TCPStack::IsUp()) {
        TCPStack::FormatIP(TCPStack::GetIP(), ipbuf);
        TCPStack::FormatIP(TCPStack::GetSubnetMask(), maskbuf);
        p = _sa(out, p, mx, "      inet "); p = _sa(out, p, mx, ipbuf);
        p = _sa(out, p, mx, "  netmask "); p = _sa(out, p, mx, maskbuf);
        p = _sa(out, p, mx, "\n      ether ");
        const uint8_t* mac = TCPStack::GetMAC();
        for (int i=0;i<6;i++) { if(i) p=_sac(out,p,mx,':'); p=_sah(out,p,mx,mac[i],2); }
        p = _sac(out, p, mx, '\n');
        const NetStats& st = TCPStack::GetStats();
        p = _sa(out, p, mx, "      RX packets "); p = _sau(out, p, mx, st.packets_rx);
        p = _sa(out, p, mx, "  bytes "); p = _sau(out, p, mx, st.bytes_rx);
        p = _sa(out, p, mx, " errors "); p = _sau(out, p, mx, st.errors_rx); p = _sac(out, p, mx, '\n');
        p = _sa(out, p, mx, "      TX packets "); p = _sau(out, p, mx, st.packets_tx);
        p = _sa(out, p, mx, "  bytes "); p = _sau(out, p, mx, st.bytes_tx);
        p = _sa(out, p, mx, " errors "); p = _sau(out, p, mx, st.errors_tx); p = _sac(out, p, mx, '\n');
    } else {
        p = _sa(out, p, mx, "      no address: the tcp/ip stack is down\n");
    }
    p = _sac(out, p, mx, '\n');
    p = _sa(out, p, mx, "lo: flags=73<UP,LOOPBACK,RUNNING>  mtu 65536\n");
    p = _sa(out, p, mx, "    inet 127.0.0.1  netmask 255.0.0.0\n");
    return p;
}

int LinuxCmds::cmd_ping(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    static const char* usage = "Usage: ping [-c count] <host>\n";
    const char* host = nullptr;
    int count = 4;
    for (int i = 1; i < argc; i++) {
        if (_seq(argv[i], "-c") && i + 1 < argc && lc_arg_is_decimal_pos(argv[i + 1])) count = _atoi(argv[++i]);
        else if (argv[i][0] == '-') return lc_fail(out, mx, "ping", argv[i], "unsupported option (only -c count)");
        else host = argv[i];
    }
    if (!host || count < 1) return _sa(out, 0, mx, usage);

    int emit_mark = 0;
    auto flush_emit = [&](int new_p) {
        KuronoShell::EmitIncrementalRange(out, emit_mark, new_p);
        emit_mark = new_p;
    };

    // an ipv6 literal goes out as icmpv6
    IPv6Core::Addr six;
    if (IPv6Core::Parse(host, &six)) {
        int p = 0, got = 0;
        for (int i = 0; i < count && p < mx - 256 && !KuronoShell::IsCommandCancelRequested(); i++) {
            int rtt_ms = 0;
            if (IPv6::Ping(six, 1000, &rtt_ms)) {
                got++;
                p = _sa(out, p, mx, "reply from "); p = _sa(out, p, mx, host);
                p = _sa(out, p, mx, ": icmp_seq="); p = _sai(out, p, mx, i + 1);
                p = _sa(out, p, mx, " time="); p = _sai(out, p, mx, rtt_ms);
                p = _sa(out, p, mx, " ms\n");
            } else {
                p = _sa(out, p, mx, "Request timeout for icmp_seq ");
                p = _sai(out, p, mx, i + 1);
                p = _sac(out, p, mx, '\n');
            }
            flush_emit(p);
        }
        if (!got) KuronoShell::SetExitStatus(1);
        return p;
    }

    IPv4Address resolved_ip = {{0, 0, 0, 0}};
    if (!Network::Resolve(host, &resolved_ip)) {
        int p = 0;
        p = _sa(out, p, mx, "ping: could not resolve ");
        p = _sa(out, p, mx, host);
        p = _sac(out, p, mx, '\n');
        KuronoShell::SetExitStatus(2);
        flush_emit(p);
        return p;
    }
    uint32_t target_ip = TCPStack::MakeIP(resolved_ip.bytes[0], resolved_ip.bytes[1],
                                          resolved_ip.bytes[2], resolved_ip.bytes[3]);

    int p = 0;
    p = _sa(out, p, mx, "PING ");
    p = _sa(out, p, mx, host);
    char ipstr[16];
    TCPStack::FormatIP(target_ip, ipstr);
    p = _sa(out, p, mx, " ("); p = _sa(out, p, mx, ipstr);
    p = _sa(out, p, mx, "), 32 bytes of data.\n");
    flush_emit(p);

    if (!TCPStack::IsUp()) {
        p = _sa(out, p, mx, "ping: TCP/IP stack unavailable on this boot\n");
        KuronoShell::SetExitStatus(2);
        flush_emit(p);
        return p;
    }

    int sent = 0, recv = 0;
    for (int i = 0; i < count && p < mx - 256; i++) {
        if (KuronoShell::IsCommandCancelRequested()) {
            p = _sa(out, p, mx, "\nping: cancelled.\n");
            flush_emit(p);
            return p;
        }
        sent++;
        int rtt_ms = 0;
        bool ok = TCPStack::Ping(target_ip, 1000, &rtt_ms);
        if (KuronoShell::IsCommandCancelRequested()) {
            p = _sa(out, p, mx, "\nping: cancelled.\n");
            flush_emit(p);
            return p;
        }
        if (ok) {
            recv++;
            p = _sa(out, p, mx, "reply from "); p = _sa(out, p, mx, ipstr);
            p = _sa(out, p, mx, ": icmp_seq="); p = _sai(out, p, mx, i + 1);
            p = _sa(out, p, mx, " time="); p = _sai(out, p, mx, rtt_ms);
            p = _sa(out, p, mx, " ms\n");
        } else {
            p = _sa(out, p, mx, "Request timeout for icmp_seq ");
            p = _sai(out, p, mx, i + 1);
            p = _sac(out, p, mx, '\n');
        }
        flush_emit(p);
    }
    p = _sa(out, p, mx, "\n--- "); p = _sa(out, p, mx, host);
    p = _sa(out, p, mx, " ping statistics ---\n");
    p = _sai(out, p, mx, sent); p = _sa(out, p, mx, " packets transmitted, ");
    p = _sai(out, p, mx, recv); p = _sa(out, p, mx, " received, ");
    int loss = sent > 0 ? ((sent - recv) * 100 / sent) : 0;
    p = _sai(out, p, mx, loss); p = _sa(out, p, mx, "% packet loss\n");
    if (!recv) KuronoShell::SetExitStatus(1);
    flush_emit(p);
    return p;
}

int LinuxCmds::cmd_wget(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _sa(out, 0, mx, "Usage: wget <url>\n");

    char* body = (char*)KernelHeap::Alloc(LINUX_HTTP_BUFFER_MAX + 1);
    if (!body) return _sa(out, 0, mx, "wget: not enough heap for download buffer\n");

    char err[160];
    int status = 0;
    int body_len = 0;
    int p = 0;
    bool cut = false;
    if (!_http_get_plain(argv[1], body, LINUX_HTTP_BUFFER_MAX + 1, &status, &body_len, err, sizeof(err), &cut)) {
        KuronoShell::SetExitStatus(1);
        p = _sa(out, 0, mx, "wget: ");
        p = _sa(out, p, mx, err[0] ? err : "download failed");
        p = _sac(out, p, mx, '\n');
        KernelHeap::Free(body);
        return p;
    }
    if (status < 200 || status >= 300) {
        KuronoShell::SetExitStatus(8);
        p = _sa(out, 0, mx, "wget: HTTP ");
        p = _sai(out, p, mx, status);
        p = _sac(out, p, mx, '\n');
        KernelHeap::Free(body);
        return p;
    }

    char host[128];
    char path[256];
    uint16_t port = 80;
    bool https = false;
    if (!_parse_http_url(argv[1], host, sizeof(host), path, sizeof(path), &port, &https)) {
        KernelHeap::Free(body);
        return _sa(out, 0, mx, "wget: unsupported URL format\n");
    }

    char file_name[64];
    _filename_from_url_path(path, file_name, sizeof(file_name));
    char save_path[128];
    int sp = 0;
    sp = _sa(save_path, sp, sizeof(save_path), "/home/user/Downloads/");
    sp = _sa(save_path, sp, sizeof(save_path), file_name);
    KVFS::Mkdirs("/home/user/Downloads");
    int werr = KVFS::WriteFile(save_path, body, (uint32_t)body_len);
    KernelHeap::Free(body);
    if (werr < 0) return lc_fail(out, mx, "wget", save_path, lc_kvfs_why(werr));

    if (cut) {
        KuronoShell::SetExitStatus(4);
        p = _sa(out, 0, mx, "wget: the body was cut, the file is incomplete (limit 512 KB)\n");
    } else p = 0;
    p = _sa(out, p, mx, "Saved ");
    p = _sai(out, p, mx, body_len);
    p = _sa(out, p, mx, " bytes to ");
    p = _sa(out, p, mx, save_path);
    p = _sac(out, p, mx, '\n');
    return p;
}

int LinuxCmds::cmd_curl(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _sa(out, 0, mx, "Usage: curl <url>\n");

    char* body = (char*)KernelHeap::Alloc(LINUX_HTTP_BUFFER_MAX + 1);
    if (!body) return _sa(out, 0, mx, "curl: not enough heap for response buffer\n");

    char err[160];
    int status = 0;
    int body_len = 0;
    bool cut = false;
    if (!_http_get_plain(argv[1], body, LINUX_HTTP_BUFFER_MAX + 1, &status, &body_len, err, sizeof(err), &cut)) {
        KuronoShell::SetExitStatus(1);
        int p = _sa(out, 0, mx, "curl: ");
        p = _sa(out, p, mx, err[0] ? err : "request failed");
        p = _sac(out, p, mx, '\n');
        KernelHeap::Free(body);
        return p;
    }
    if (status < 200 || status >= 300) {
        int p = _sa(out, 0, mx, "curl: HTTP ");
        p = _sai(out, p, mx, status);
        if (body_len > 0) {
            p = _sa(out, p, mx, "\n");
            int copy = body_len;
            if (copy > mx - p - 1) copy = mx - p - 1;
            for (int i = 0; i < copy; i++) out[p++] = body[i];
            out[p] = 0;
        } else {
            p = _sac(out, p, mx, '\n');
        }
        KernelHeap::Free(body);
        return p;
    }

    int p = 0;
    int copy = body_len;
    const bool clipped = copy > mx - 64;
    if (clipped) copy = mx - 64;
    for (int i = 0; i < copy; i++) out[p++] = body[i];
    out[p] = 0;
    if (clipped || cut) {
        KuronoShell::SetExitStatus(cut ? 18 : 23);
        p = _sa(out, p, mx, cut ? "\n[curl: the body was cut]\n" : "\n[curl: output truncated]\n");
    }
    KernelHeap::Free(body);
    return p;
}

// linux-exec runs a program through real linux syscalls. It creates a linux process context,
// dispatches the syscalls and returns the captured console output to the shell.

int LinuxCmds::cmd_linux_exec(KuronoShell* sh, int argc, const char** argv,
                               char* out, int mx) {
    (void)sh;
    if (argc < 2) {
        int p = 0;
        p = _sa(out, p, mx, "Usage: linux-exec <program> [args...]\n");
        p = _sa(out, p, mx, "Runs a program through the Linux syscall ABI layer.\n");
        p = _sa(out, p, mx, "All I/O goes through real int 0x80 syscalls.\n\n");
        p = _sa(out, p, mx, "Available programs:\n");
        p = _sa(out, p, mx, "  hello   - Hello world via sys_write\n");
        p = _sa(out, p, mx, "  uname   - System info via sys_uname\n");
        p = _sa(out, p, mx, "  getpid  - Process ID via sys_getpid\n");
        p = _sa(out, p, mx, "  pwd     - Working directory via sys_getcwd\n");
        p = _sa(out, p, mx, "  ls      - Directory listing via sys_getdents64\n");
        p = _sa(out, p, mx, "  cat <f> - Read file via sys_open/sys_read\n");
        p = _sa(out, p, mx, "  mkdir <d> - Create dir via sys_mkdir\n");
        p = _sa(out, p, mx, "  stat <f> - File info via sys_stat\n");
        p = _sa(out, p, mx, "  sleep <n> - Sleep N seconds via sys_nanosleep\n");
        p = _sa(out, p, mx, "  echo <text> - Echo via sys_write\n");
        p = _sa(out, p, mx, "  write <f> <txt> - Write file via sys_open/sys_write\n");
        p = _sa(out, p, mx, "  id      - User info via sys_getuid/sys_getgid\n");
        return p;
    }

    // shift argv to skip "linux-exec"
    return LinuxSyscall::RunProgram(argv[1], argc - 1, argv + 1, out, mx);
}

//  syscall - direct linux syscall test interface
//  lets users call specific syscall numbers directly.

int LinuxCmds::cmd_syscall(KuronoShell* sh, int argc, const char** argv,
                            char* out, int mx) {
    (void)sh;
    if (argc < 2) {
        int p = 0;
        p = _sa(out, p, mx, "Usage: syscall <number> [arg1] [arg2] [arg3]\n");
        p = _sa(out, p, mx, "Common syscalls: 4=write, 20=getpid, 39=mkdir, 122=uname\n");
        p = _sa(out, p, mx, "Example: syscall 20  (returns PID)\n");
        return p;
    }

    uint32_t num = (uint32_t)_atoi(argv[1]);
    uint32_t a1 = (argc > 2) ? (uint32_t)_atoi(argv[2]) : 0;
    uint32_t a2 = (argc > 3) ? (uint32_t)_atoi(argv[3]) : 0;
    uint32_t a3 = (argc > 4) ? (uint32_t)_atoi(argv[4]) : 0;

    // creates a process for the call when none is active.
    bool created = false;
    if (!LinuxSyscall::Current()) {
        LinuxSyscall::SetCurrent(LinuxSyscall::CreateProcess("syscall_test", 0, 0));
        created = true;
    }

    LinuxSyscall::ClearConsoleOutput();
    int32_t ret = LinuxSyscall::Dispatch(num, a1, a2, a3, 0, 0);

    int p = 0;
    p = _sa(out, p, mx, "syscall(");
    p = _sai(out, p, mx, (int)num);
    p = _sa(out, p, mx, ") = ");
    p = _sai(out, p, mx, ret);
    p = _sac(out, p, mx, '\n');

    // if there's captured console output, append it
    if (LinuxSyscall::HasConsoleOutput()) {
        p = _sa(out, p, mx, "--- output ---\n");
        p += LinuxSyscall::ReadConsoleOutput(out + p, mx - p - 1);
        out[p] = 0;
    }

    if (created) {
        LinuxProcess* cur = LinuxSyscall::Current();
        if (cur) {
            int idx = LinuxSyscall::SlotOf(cur);   // pids are not slot+100 any more
            LinuxSyscall::DestroyProcess(idx);
            LinuxSyscall::SetCurrent(-1);
        }
    }

    return p;
}

// vm - hypervisor and virtual machine management. The subcommands are handled in the code below.

// tiny 16-bit real-mode guest code that writes "kurono vm ok\n" to com1
// (port 0x3f8) and then hlts. this serves as a boot-test without needing
// a real linux bzimage.
static const uint8_t tiny_guest_code[] = {
    // mov si, msg
    0xBE, 0x10, 0x00,          // be 10 00       mov si, 0x0010
    // .loop:
    0xAC,                       // ac             lodsb
    0x08, 0xC0,                 // 08 c0          or al, al
    0x74, 0x06,                 // 74 06          jz .done
    0xBA, 0xF8, 0x03,          // ba f8 03       mov dx, 0x3f8
    0xEE,                       // ee             out dx, al
    0xEB, 0xF5,                 // eb f5          jmp .loop
    // .done:
    0xF4,                       // f4             hlt
    // msg: "kurono vm ok\r\n"
    'K','U','R','O','N','O',' ','V','M',' ','O','K','\r','\n',0
};

// kld reload <family> [/vfs/path | NAME.ELF on the KURONO partition]: copy the
// new container image over /usr/bin/kld-<family>, stop the running instance,
// the supervisor loads the new one (needs kurono.kld.sup=1)
int LinuxCmds::cmd_kld(KuronoShell*, int argc, const char** argv, char* out, int mx) {
    if (argc >= 3 && _seq(argv[1], "table")) {   // for a build on this machine: tools/devkit/kwork.sh
        uint32_t n = 0;
        char* t = KldAuto::TableSource(&n);
        if (!t) return _sa(out, 0, mx, "kld table: this kernel has no driver table\n");
        char path[KVFS_MAX_PATH]; int k = 0, a = 0;          // what a program calls /tmp is /system/tmp here
        const char* tmp = "/tmp/"; while (a < 5 && argv[2][a] == tmp[a]) a++;
        for (const char* q = a == 5 ? "/system" : ""; *q; q++) path[k++] = *q;
        for (const char* q = argv[2]; *q && k < KVFS_MAX_PATH - 1; q++) path[k++] = *q;
        path[k] = 0;
        const int wr = KVFS::WriteFile(path, t, n);
        KernelHeap::Free(t);
        return _sa(out, 0, mx, wr == 0 ? "the driver table was written\n" : "kld table: could not write the file\n");
    }
    if (argc < 3 || !_seq(argv[1], "reload"))
        return _sa(out, 0, mx, "usage: kld table <file>\n       kld reload <family> [/path/new.elf | NAME.ELF]\n  loads a NEW driver image (needs kurono.kld.sup=1); to restart a running or stopped\n  driver without a new image use `kos driver restart NAME` (list: kos driver list)\n  family: e1000e iwlwifi drmcirrus bochs i915\n");
    const char* fam = argv[2];
    char dst[64]; int di = 0;
    for (const char* w = "/usr/bin/kld-"; *w; w++) dst[di++] = *w;
    for (const char* w = fam; *w && di < 62; w++) dst[di++] = *w;
    dst[di] = 0;
    if (!KldSupervisor::Enabled()) return _sa(out, 0, mx, "kld reload: the supervisor is off (boot with kurono.kld.sup=1)\n");
    if (!KldSupervisor::Running(fam) && !KldSupervisor::Parked(fam)) return _sa(out, 0, mx, "kld reload: that family has no container on this start (to start/restart a driver: kos driver restart NAME)\n");
    int p = 0;
    if (argc > 3) {
        const char* a = argv[3];
        uint8_t* buf = nullptr; uint64_t sz = 0;
        if (a[0] == '/') {
            int fs = KVFS::GetFileSize(a);
            if (fs > 0 && (buf = (uint8_t*)KernelHeap::Alloc((uint64_t)fs))) {
                if (KVFS::ReadFile(a, buf, (uint32_t)fs) == fs) sz = (uint64_t)fs;
            }
        } else {
            char n83[12];
            for (int k = 0; k < 11; k++) n83[k] = ' ';
            n83[11] = 0;
            int k = 0, j = 0;
            while (a[j] && a[j] != '.' && k < 8) { char c = a[j++]; n83[k++] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
            while (a[j] && a[j] != '.') j++;
            if (a[j] == '.') j++;
            k = 8;
            while (a[j] && k < 11) { char c = a[j++]; n83[k++] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
            uint64_t fsz = 0;
            if (DiskLog::StatRootFile(n83, &fsz) == 0 && fsz > 0 && fsz < (256ull << 20) &&
                (buf = (uint8_t*)KernelHeap::Alloc(fsz)) && DiskLog::ReadRootFile(n83, buf, fsz, nullptr) == 0)
                sz = fsz;
        }
        bool elf = sz > 4 && buf[0] == 0x7F && buf[1] == 'E' && buf[2] == 'L' && buf[3] == 'F';
        int wr = elf ? KVFS::WriteFile(dst, buf, (uint32_t)sz) : -1;
        if (buf) KernelHeap::Free(buf);
        if (wr < 0) return _sa(out, 0, mx, elf ? "kld reload: could not write the new image\n" : "kld reload: the new file is missing or not an ELF\n");
        KVFS::Chmod(dst, 0755);
        p = _sa(out, p, mx, "new image: ");
        p = _sa(out, p, mx, dst);
        p = _sac(out, p, mx, '\n');
    }
    uint32_t before = KldSupervisor::ReloadCount(fam);
    const bool parked = !KldSupervisor::Running(fam);   // it gave up or is switched off: nothing to stop first
    uint64_t t0 = Timer::GetRealMs64();
    if (KldSupervisor::RequestReload(fam) != 0) return _sa(out, p, mx, "kld reload: request refused\n");
    // wait for the old instance to go and the new one to be running
    bool ok = false;
    while (Timer::GetRealMs64() - t0 < 60000) {
        if ((KldSupervisor::ReloadCount(fam) != before || parked) && KldSupervisor::Running(fam)) { ok = true; break; }
        Scheduler::SleepMs(50);
    }
    p = _sa(out, p, mx, ok ? "kld reload: new container running after " : "kld reload: no new container after ");
    char d[16]; int n = 0; uint64_t ms = Timer::GetRealMs64() - t0;
    if (!ms) d[n++] = '0';
    while (ms && n < 15) { d[n++] = (char)('0' + ms % 10); ms /= 10; }
    while (n) p = _sac(out, p, mx, d[--n]);
    return _sa(out, p, mx, " ms\n");
}

int LinuxCmds::cmd_vm(KuronoShell* sh, int argc, const char** argv,
                       char* out, int mx) {
    (void)sh;

    if (argc < 2) {
        int p = 0;
        p = _sa(out, p, mx, "Usage: vm <subcommand>\n\n");
        p = _sa(out, p, mx, "Subcommands:\n");
        p = _sa(out, p, mx, "  status       Show hypervisor/VM state\n");
        p = _sa(out, p, mx, "  create [N]   Create VM with N MB RAM (default: 16)\n");
        p = _sa(out, p, mx, "  run [N]      Run VM (max N exits, 0=unlimited)\n");
        p = _sa(out, p, mx, "  pause        Pause VM execution\n");
        p = _sa(out, p, mx, "  resume       Resume VM execution\n");
        p = _sa(out, p, mx, "  destroy      Destroy VM and free resources\n");
        p = _sa(out, p, mx, "  serial       Read guest serial output (COM1)\n");
        p = _sa(out, p, mx, "  regs         Dump guest CPU registers\n");
        p = _sa(out, p, mx, "  info         Show VM statistics\n");
        if (_guest_tools_enabled() && _guest_is_alpine())
            p = _sa(out, p, mx, "  boot-alpine  Boot Alpine Linux + extract drivers\n");
        if (_guest_tools_enabled() && _guest_is_debian())
            p = _sa(out, p, mx, "  boot-debian  Boot embedded Debian minbase guest\n");
        p = _sa(out, p, mx, "  boot-test    Create+run minimal test guest\n");
        p = _sa(out, p, mx, "\nBackground Linux VM:\n");
        p = _sa(out, p, mx, "  start [alpine|debian] [MB]  Boot the guest in the background (default: the settings distro)\n");
        p = _sa(out, p, mx, "  stop | kill  Clean poweroff / immediate stop\n");
        p = _sa(out, p, mx, "  term         Open the Linux terminal window\n");
        p = _sa(out, p, mx, "  term new [cmd]  Another Linux terminal: foot in the guest, its own window\n");
        p = _sa(out, p, mx, "  state        Guest state, disk, network counters\n");
        p = _sa(out, p, mx, "  log [bytes]  Tail of the guest console\n");
        p = _sa(out, p, mx, "  send <text>  Type a line into the guest console\n");
        p = _sa(out, p, mx, "  agent <cmd>  Send a command to the guest agent\n");
        p = _sa(out, p, mx, "  run <cmd>    Start a guest program (GUI apps open as Kurono windows)\n");
        p = _sa(out, p, mx, "  exec <cmd>   Run a guest command and show its output\n");
        p = _sa(out, p, mx, "\nKurono as the guest (test a new kernel without rebooting):\n");
        p = _sa(out, p, mx, "  kurono <elf> [MB] [cmdline]  Boot a multiboot2 kurono_base.elf (vfs path or KURONO root name)\n");
        p = _sa(out, p, mx, "  snap <png>   Save the Kurono guest's screen as a png (/vfs/path, or NAME.PNG in the KURONO root)\n");
        p = _sa(out, p, mx, "  type <text> | key <name>  Type into the Kurono guest (ps/2)\n");
        p = _sa(out, p, mx, "  kloop [clean] [secs] [MB] [cmdline]  Build vmshare/src.tar in Alpine (incremental), boot it as a guest, log + snap, kill\n");
        return p;
    }

    const char* sub = argv[1];

    // the whole kernel dev loop: vm kloop [clean] [boot secs] [guest MB] [guest cmdline...]
    if (_seq(sub, "kloop")) {
        uint32_t secs = 60, mb = 0;
        int ai = 2;
        bool clean = argc > ai && _seq(argv[ai], "clean");
        if (clean) ai++;
        if (argc > ai && argv[ai][0] >= '0' && argv[ai][0] <= '9') secs = (uint32_t)_atoi(argv[ai++]);
        if (argc > ai && argv[ai][0] >= '0' && argv[ai][0] <= '9') mb = (uint32_t)_atoi(argv[ai++]);
        static char kcmd[256]; int ci = 0;
        for (; ai < argc && ci < 250; ai++) {
            if (ci) kcmd[ci++] = ' ';
            for (const char* w = argv[ai]; *w && ci < 254; w++) kcmd[ci++] = *w;
        }
        kcmd[ci] = 0;
        return KLoop::Run(secs, mb, clean, kcmd, out, mx);
    }
    // ktest: vm ktest <elf> [secs] [MB] [cmdline...]: boot a built kernel as a guest,
    // snap it, judge its log, PASS/FAIL as the exit status
    if (_seq(sub, "ktest")) {
        if (argc < 3) { KuronoShell::SetExitStatus(2); return _sa(out, 0, mx, "usage: vm ktest <kurono_base.elf> [--cpus N] [secs] [MB] [kernel cmdline]\n"); }
        uint32_t secs = 90, mb = 0;
        int cpus = 1;
        int ai = 3;
        if (argc > ai + 1 && _seq(argv[ai], "--cpus")) { cpus = _atoi(argv[ai + 1]); ai += 2; }
        if (argc > ai && argv[ai][0] >= '0' && argv[ai][0] <= '9') secs = (uint32_t)_atoi(argv[ai++]);
        if (argc > ai && argv[ai][0] >= '0' && argv[ai][0] <= '9') mb = (uint32_t)_atoi(argv[ai++]);
        static char kc[256]; int ci = 0;
        for (; ai < argc && ci < 250; ai++) {
            if (ci) kc[ci++] = ' ';
            for (const char* w = argv[ai]; *w && ci < 254; w++) kc[ci++] = *w;
        }
        kc[ci] = 0;
        return KLoop::Test(argv[2], secs, mb, kc, out, mx, cpus);
    }
    // kurono guest: vm kurono /home/user/k.elf 1024 kurono.autologin=1 ...
    if (_seq(sub, "kurono")) {
        if (argc < 3) return _sa(out, 0, mx, "usage: vm kurono <elf: /vfs/path or KGUEST.ELF> [MB] [kernel cmdline]\n");
        char src[128]; int si = 0;
        const char* a2 = argv[2];
        if (a2[0] == '/') {
            while (a2[si] && si < 127) { src[si] = a2[si]; si++; }
            src[si] = 0;
        } else {   // KURONO root file: NAME.EXT -> 11 char 8.3, upper case
            for (int k = 0; k < 11; k++) src[k] = ' ';
            src[11] = 0;
            int k = 0, j = 0;
            while (a2[j] && a2[j] != '.' && k < 8) { char c = a2[j++]; src[k++] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
            while (a2[j] && a2[j] != '.') j++;
            if (a2[j] == '.') j++;
            k = 8;
            while (a2[j] && k < 11) { char c = a2[j++]; src[k++] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
        }
        uint32_t mb = 0;
        int ai = 3;
        if (argc > 3 && argv[3][0] >= '0' && argv[3][0] <= '9') { mb = (uint32_t)_atoi(argv[3]); ai = 4; }
        char cmd[256]; int ci = 0;
        for (; ai < argc && ci < 250; ai++) {
            if (ci) cmd[ci++] = ' ';
            for (const char* w = argv[ai]; *w && ci < 254; w++) cmd[ci++] = *w;
        }
        cmd[ci] = 0;
        if (!VMHost::StartKurono(src, mb, cmd)) {
            int p = _sa(out, 0, mx, "vm kurono: ");
            p = _sa(out, p, mx, VMHost::LastError());
            return _sac(out, p, mx, '\n');
        }
        return _sa(out, 0, mx, "vm kurono: starting; its log is 'vm log', its screen 'vm snap <png>', stop with 'vm kill'\n");
    }
    // type into the kurono guest: vm type <text...> ; vm key enter|esc|tab|backspace|up|down|left|right
    if (_seq(sub, "type") || _seq(sub, "key")) {
        if (argc < 3) return _sa(out, 0, mx, "usage: vm type <text> | vm key <enter|esc|tab|backspace|up|down|left|right|space>\n");
        if (VMHost::GetState() != VMHost::VMH_RUNNING) return _sa(out, 0, mx, "vm: no guest running\n");
        if (_seq(sub, "key")) {
            for (int a = 2; a < argc; a++)
                if (!VI8042::InjectKeyName(argv[a])) return _sa(out, 0, mx, "vm key: unknown key\n");
            return _sa(out, 0, mx, "vm key: sent\n");
        }
        for (int a = 2; a < argc; a++) {
            if (a > 2) VI8042::InjectText(" ");
            VI8042::InjectText(argv[a]);
        }
        return _sa(out, 0, mx, "vm type: sent\n");
    }
    if (_seq(sub, "work")) return WorkGuest::Command(argc, argv, out, mx);   // the workshop's test guest (kwork)
    if (_seq(sub, "snap")) {
        if (argc < 3) return _sa(out, 0, mx, "usage: vm snap <png path>\n");
        char msg[96];
        int n = VMHost::SnapKurono(argv[2], msg, sizeof(msg));
        int p = _sa(out, 0, mx, n > 0 ? "vm snap: wrote " : "vm snap: ");
        p = _sa(out, p, mx, n > 0 ? argv[2] : msg);
        return _sac(out, p, mx, '\n');
    }

    if (_seq(sub, "status")) {
        if (Hypervisor::IsOwned()) return VMHost::Status(out, mx);   // the background vm
        int p = 0;
        p = _sa(out, p, mx, "Hypervisor Status\n");
        p = _sa(out, p, mx, "  Hardware: ");
        if (Hypervisor::IsAvailable()) {
            p = _sa(out, p, mx, "available (");
            p = _sa(out, p, mx, VMM::GetType() == 1 ? "Intel VT-x" : "AMD-V");
            p = _sa(out, p, mx, ")\n");
        } else {
            p = _sa(out, p, mx, "not available\n");
        }
        p = _sa(out, p, mx, "  VM state: ");
        switch (Hypervisor::GetState()) {
            case VM_STATE_UNINITIALIZED: p = _sa(out, p, mx, "UNINITIALIZED"); break;
            case VM_STATE_CREATED:       p = _sa(out, p, mx, "CREATED");       break;
            case VM_STATE_RUNNING:       p = _sa(out, p, mx, "RUNNING");       break;
            case VM_STATE_PAUSED:        p = _sa(out, p, mx, "PAUSED");        break;
            case VM_STATE_HALTED:        p = _sa(out, p, mx, "HALTED");        break;
            case VM_STATE_CRASHED:       p = _sa(out, p, mx, "CRASHED");       break;
            case VM_STATE_REBOOTING:     p = _sa(out, p, mx, "REBOOTING");     break;
            case VM_STATE_DESTROYED:     p = _sa(out, p, mx, "DESTROYED");     break;
        }
        p = _sac(out, p, mx, '\n');
        if (Hypervisor::GetState() >= VM_STATE_CREATED &&
            Hypervisor::GetState() <= VM_STATE_PAUSED) {
            const VMStats& st = Hypervisor::GetStats();
            p = _sa(out, p, mx, "  Exits:  ");
            p = _sau(out, p, mx, st.total_exits);
            p = _sa(out, p, mx, " (I/O: ");
            p = _sau(out, p, mx, st.io_exits);
            p = _sa(out, p, mx, ", MMIO: ");
            p = _sau(out, p, mx, st.mmio_exits);
            p = _sa(out, p, mx, ")\n");
            p = _sa(out, p, mx, "  Serial: TX=");
            p = _sau(out, p, mx, st.serial_bytes_tx);
            p = _sa(out, p, mx, " RX=");
            p = _sau(out, p, mx, st.serial_bytes_rx);
            p = _sac(out, p, mx, '\n');
        }
        return p;
    }

    // settings > linux turned off: the linux vm commands refuse
    if (!VMHost::Enabled() && (_seq(sub, "run") || _seq(sub, "start") || _seq(sub, "term")))
        return _sa(out, 0, mx, "vm: Linux is turned off. Turn it on in Settings > Linux.\n");
    if (_seq(sub, "run") && Hypervisor::IsOwned()) {   // the background vm is up: start a guest program
        char line[180]; int li = 0;
        const char* pre = "run ";
        while (*pre) line[li++] = *pre++;
        for (int a = 2; a < argc && li < 170; a++) {
            if (a > 2) line[li++] = ' ';
            for (const char* w = argv[a]; *w && li < 175; w++) line[li++] = *w;
        }
        line[li] = 0;
        if (argc < 3) return _sa(out, 0, mx, "usage: vm run <command>\n");
        if (!VMHost::AgentReady()) return _sa(out, 0, mx, "vm: guest agent not connected (vm start first)\n");
        if (!VMHost::AgentSend(line)) return lc_fail(out, mx, "vm run", nullptr, "could not send to the guest agent");
        return _sa(out, 0, mx, "vm: sent to the guest agent to start\n");
    }
    // the kguest client channel (virt/guestctl.h). xprep lays kxfer and xrun into the guest.
    // xrun <id> [secs] runs vmshare/.kx-<id>.sh and sends its stdout and stderr back to vmshare.
    // wait [secs] blocks until the agent answers. Each one sets the exit status that kcmd reports.
    if (_seq(sub, "xprep")) {
        char msg[160];
        bool ok = GuestCtl::Prepare(msg, sizeof(msg));
        KuronoShell::SetExitStatus(ok ? 0 : 1);
        int p = _sa(out, 0, mx, ok ? (msg[0] ? msg : "guest tools ready") : msg);
        return _sac(out, p, mx, '\n');
    }
    if (_seq(sub, "xrun")) {
        if (argc < 3) { KuronoShell::SetExitStatus(2); return _sa(out, 0, mx, "usage: vm xrun <id> [timeout secs]\n"); }
        uint32_t secs = argc > 3 ? (uint32_t)_atoi(argv[3]) : 600;
        char msg[200];
        int rc = GuestCtl::Run(argv[2], secs, msg, sizeof(msg));
        KuronoShell::SetExitStatus(rc);
        int p = 0;
        if (msg[0]) { p = _sa(out, p, mx, "vm xrun: "); p = _sa(out, p, mx, msg); if (p && out[p - 1] != '\n') p = _sac(out, p, mx, '\n'); }
        return p;
    }
    if (_seq(sub, "wait")) {
        uint32_t secs = argc > 2 ? (uint32_t)_atoi(argv[2]) : 180;
        bool ok = VMHost::WaitAgent(secs * 1000u);
        KuronoShell::SetExitStatus(ok ? 0 : 1);
        if (ok) return _sa(out, 0, mx, "vm: guest agent ready\n");
        int p = _sa(out, 0, mx, "vm: no guest agent (state ");
        p = _sa(out, p, mx, VMHost::StateName());
        if (VMHost::LastError() && VMHost::LastError()[0]) { p = _sa(out, p, mx, ": "); p = _sa(out, p, mx, VMHost::LastError()); }
        return _sa(out, p, mx, ")\n");
    }
    if (_seq(sub, "exec")) {      // run a guest command, show its output
        if (argc < 3) return _sa(out, 0, mx, "usage: vm exec <command>\n");
        if (!VMHost::AgentReady()) return _sa(out, 0, mx, "vm: guest agent not connected (vm start first)\n");
        char cmd_buf[512]; int ci = 0;
        for (int a = 2; a < argc && ci < 500; a++) {
            if (a > 2) cmd_buf[ci++] = ' ';
            const char* w = argv[a];
            while (*w && ci < 500) cmd_buf[ci++] = *w++;
        }
        cmd_buf[ci] = 0;
        static char result[16384];
        int rc = -1;
        int n = VMHost::Exec(cmd_buf, result, (int)sizeof(result), 600000, &rc);
        int p = 0;
        if (n < 0) return _sa(out, 0, mx, "vm: the guest command timed out\n");
        p = _sa(out, p, mx, "guest $ ");
        p = _sa(out, p, mx, cmd_buf);
        p = _sac(out, p, mx, '\n');
        int copy = n; if (p + copy >= mx - 24) copy = mx - p - 24;
        for (int i = 0; i < copy; i++) out[p++] = result[i];
        if (p > 0 && out[p - 1] != '\n') p = _sac(out, p, mx, '\n');
        p = _sa(out, p, mx, "guest exit ");
        p = _sai(out, p, mx, rc);
        return _sac(out, p, mx, '\n');
    }
    if (_seq(sub, "create")) {
        if (Hypervisor::IsOwned()) return _sa(out, 0, mx, "vm: the background vm owns the hypervisor (vm stop first)\n");
        if (Hypervisor::GetState() != VM_STATE_UNINITIALIZED &&
            Hypervisor::GetState() != VM_STATE_DESTROYED) {
            return _sa(out, 0, mx, "vm: VM already exists. Use 'vm destroy' first.\n");
        }

        Hypervisor::Init();

        VMConfig cfg;
        cfg.SetDefaults();
        if (argc > 2) cfg.ram_mb = (uint32_t)_atoi(argv[2]);
        if (cfg.ram_mb < 4) cfg.ram_mb = 4;
        if (cfg.ram_mb > 512) cfg.ram_mb = 512;

        if (!Hypervisor::CreateVM(cfg)) {
            return _sa(out, 0, mx, "vm create: failed (hardware virtualization may not be available)\n");
        }

        int p = 0;
        p = _sa(out, p, mx, "VM created: ");
        p = _sau(out, p, mx, cfg.ram_mb);
        p = _sa(out, p, mx, " MB RAM, serial=");
        p = _sa(out, p, mx, cfg.enable_serial ? "on" : "off");
        p = _sa(out, p, mx, ", disk=");
        p = _sa(out, p, mx, cfg.enable_disk ? "on" : "off");
        p = _sac(out, p, mx, '\n');
        return p;
    }

    if (_seq(sub, "run")) {
        if (Hypervisor::IsOwned()) return _sa(out, 0, mx, "vm: the background vm owns the hypervisor (vm stop first)\n");
        if (Hypervisor::GetState() != VM_STATE_CREATED &&
            Hypervisor::GetState() != VM_STATE_PAUSED) {
            return _sa(out, 0, mx, "vm run: no VM ready. Use 'vm create' first.\n");
        }

        uint32_t max_exits = 1000; // safe default
        if (argc > 2) max_exits = (uint32_t)_atoi(argv[2]);
        if (max_exits == 0) max_exits = 10000; // cap for safety

        VMState result = Hypervisor::RunVM(max_exits);

        // read any serial output produced during the run
        int p = 0;
        if (Hypervisor::HasSerialOutput()) {
            p = _sa(out, p, mx, "--- Guest Serial Output ---\n");
            p += Hypervisor::ReadSerialOutput(out + p, mx - p - 64);
            out[p] = 0;
            p = _sa(out, p, mx, "\n--- End Serial Output ---\n");
        }

        p = _sa(out, p, mx, "VM ");
        switch (result) {
            case VM_STATE_HALTED:    p = _sa(out, p, mx, "halted");   break;
            case VM_STATE_CRASHED:   p = _sa(out, p, mx, "crashed");  break;
            case VM_STATE_PAUSED:    p = _sa(out, p, mx, "paused");   break;
            case VM_STATE_REBOOTING: p = _sa(out, p, mx, "rebooting"); break;
            default:                 p = _sa(out, p, mx, "stopped");  break;
        }
        p = _sa(out, p, mx, " after ");
        p = _sau(out, p, mx, Hypervisor::GetStats().total_exits);
        p = _sa(out, p, mx, " exits\n");
        return p;
    }

    if (_seq(sub, "pause")) {
        if (Hypervisor::IsOwned()) return _sa(out, 0, mx, "vm: the background vm owns the hypervisor (vm stop first)\n");
        if (Hypervisor::GetState() != VM_STATE_RUNNING) return lc_fail(out, mx, "vm pause", nullptr, "no running vm");
        Hypervisor::PauseVM();
        if (Hypervisor::GetState() != VM_STATE_PAUSED) return lc_fail(out, mx, "vm pause", nullptr, "the vm did not pause");
        return _sa(out, 0, mx, "VM paused\n");
    }

    if (_seq(sub, "resume")) {
        if (Hypervisor::IsOwned()) return _sa(out, 0, mx, "vm: the background vm owns the hypervisor (vm stop first)\n");
        if (Hypervisor::GetState() != VM_STATE_PAUSED) return lc_fail(out, mx, "vm resume", nullptr, "no paused vm");
        Hypervisor::ResumeVM();
        if (Hypervisor::GetState() != VM_STATE_RUNNING) return lc_fail(out, mx, "vm resume", nullptr, "the vm did not resume");
        return _sa(out, 0, mx, "VM resumed (use vm run to execute it)\n");
    }

    if (_seq(sub, "destroy")) {
        if (Hypervisor::IsOwned()) return _sa(out, 0, mx, "vm: the background vm owns the hypervisor (vm stop first)\n");
        if (Hypervisor::GetState() == VM_STATE_UNINITIALIZED || Hypervisor::GetState() == VM_STATE_DESTROYED)
            return lc_fail(out, mx, "vm destroy", nullptr, "there is no vm");
        Hypervisor::DestroyVM();
        if (Hypervisor::GetState() != VM_STATE_DESTROYED && Hypervisor::GetState() != VM_STATE_UNINITIALIZED)
            return lc_fail(out, mx, "vm destroy", nullptr, "the vm is still there");
        return _sa(out, 0, mx, "VM destroyed\n");
    }

    if (_seq(sub, "serial")) {
        if (!Hypervisor::HasSerialOutput()) {
            return _sa(out, 0, mx, "(no serial output from guest)\n");
        }
        int p = 0;
        p = _sa(out, p, mx, "--- Guest COM1 ---\n");
        p += Hypervisor::ReadSerialOutput(out + p, mx - p - 32);
        out[p] = 0;
        p = _sa(out, p, mx, "\n--- End ---\n");
        return p;
    }

    if (_seq(sub, "regs")) {
        if (Hypervisor::IsOwned()) return _sa(out, 0, mx, "vm: the background vm owns the hypervisor (vm stop first)\n");
        if (Hypervisor::GetState() == VM_STATE_UNINITIALIZED || Hypervisor::GetState() == VM_STATE_DESTROYED)
            return lc_fail(out, mx, "vm regs", nullptr, "there is no vm");
        Hypervisor::DumpGuestRegs();
        return _sa(out, 0, mx, "(register dump sent to serial log)\n");
    }

    if (_seq(sub, "info")) {
        const VMStats& st = Hypervisor::GetStats();
        int p = 0;
        p = _sa(out, p, mx, "VM Statistics:\n");
        p = _sa(out, p, mx, "  Total exits:    "); p = _sau(out, p, mx, st.total_exits);    p = _sac(out, p, mx, '\n');
        p = _sa(out, p, mx, "  I/O exits:      "); p = _sau(out, p, mx, st.io_exits);       p = _sac(out, p, mx, '\n');
        p = _sa(out, p, mx, "  MMIO exits:     "); p = _sau(out, p, mx, st.mmio_exits);     p = _sac(out, p, mx, '\n');
        p = _sa(out, p, mx, "  HLT exits:      "); p = _sau(out, p, mx, st.hlt_exits);      p = _sac(out, p, mx, '\n');
        p = _sa(out, p, mx, "  IRQ injections: "); p = _sau(out, p, mx, st.irq_injections); p = _sac(out, p, mx, '\n');
        p = _sa(out, p, mx, "  Run cycles:     "); p = _sau(out, p, mx, st.run_cycles);     p = _sac(out, p, mx, '\n');
        p = _sa(out, p, mx, "  Serial TX:      "); p = _sau(out, p, mx, st.serial_bytes_tx); p = _sac(out, p, mx, '\n');
        p = _sa(out, p, mx, "  Serial RX:      "); p = _sau(out, p, mx, st.serial_bytes_rx); p = _sac(out, p, mx, '\n');
        p = _sa(out, p, mx, "  Disk reads:     "); p = _sau(out, p, mx, st.disk_reads);     p = _sac(out, p, mx, '\n');
        p = _sa(out, p, mx, "  Disk writes:    "); p = _sau(out, p, mx, st.disk_writes);    p = _sac(out, p, mx, '\n');
        return p;
    }

    // vm boot-alpine - boot embedded alpine linux with driver extraction
    if (_seq(sub, "boot-alpine")) {
        if (Hypervisor::IsOwned()) return _sa(out, 0, mx, "vm: the background vm owns the hypervisor (vm stop first)\n");
        if (!_guest_tools_enabled() || !_guest_is_alpine()) {
            return _sa(out, 0, mx, "boot-alpine: Alpine guest is not the selected Linux profile. Use Settings > Linux.\n");
        }
        int p = 0;

        uint32_t max_exits = 250000;
        if (argc > 2) max_exits = (uint32_t)_atoi(argv[2]);
        if (max_exits == 0) max_exits = 250000;

        p = _sa(out, p, mx, "boot-alpine: Booting Alpine Linux (");
        p = _sau(out, p, mx, max_exits);
        p = _sa(out, p, mx, " max exits)...\n");

        bool ok = Hypervisor::BootAlpineWithExtraction(max_exits);

        if (ok) {
            p = _sa(out, p, mx, "Alpine Linux booted successfully.\n");
        } else {
            p = _sa(out, p, mx, "Alpine Linux boot failed.\n");
            p = _append_alpine_boot_diagnostics(out, p, mx);
        }

        // show boot log
        int loglen = Hypervisor::GetAlpineBootLogLen();
        if (loglen > 0) {
            p = _sa(out, p, mx, "\n--- Alpine Boot Log (");
            p = _sai(out, p, mx, loglen);
            p = _sa(out, p, mx, " bytes) ---\n");
            const char* log = Hypervisor::GetAlpineBootLog();
            int copy = loglen;
            if (p + copy >= mx - 64) copy = mx - p - 64;
            for (int i = 0; i < copy && p < mx - 1; i++) out[p++] = log[i];
            out[p] = 0;
            p = _sa(out, p, mx, "\n--- End Boot Log ---\n");
        }

        // show vm stats
        const VMStats& st = Hypervisor::GetStats();
        p = _sa(out, p, mx, "VM Exits: ");
        p = _sau(out, p, mx, st.total_exits);
        p = _sa(out, p, mx, ", Serial TX: ");
        p = _sau(out, p, mx, st.serial_bytes_tx);
        p = _sa(out, p, mx, ", State: ");
        switch (Hypervisor::GetState()) {
            case VM_STATE_RUNNING: p = _sa(out, p, mx, "RUNNING"); break;
            case VM_STATE_HALTED:  p = _sa(out, p, mx, "HALTED");  break;
            case VM_STATE_CRASHED: p = _sa(out, p, mx, "CRASHED"); break;
            default:               p = _sa(out, p, mx, "OTHER");   break;
        }
        p = _sac(out, p, mx, '\n');
        return p;
    }

    // background linux vm (see virt/vm_host.cpp)
    if (_seq(sub, "start")) {
        // no distro word: the one chosen in settings > linux (or kurono.vmdistro=)
        int distro = VMHost::SelectedDistro();
        uint32_t ram = 0;
        for (int a = 2; a < argc; a++) {
            if (_seq(argv[a], "debian")) distro = VMHost::DISTRO_DEBIAN;
            else if (_seq(argv[a], "alpine")) distro = VMHost::DISTRO_ALPINE;
            else if (_seq(argv[a], "mylinux")) distro = VMHost::DISTRO_OWN;   // the installed linux
            else ram = (uint32_t)_atoi(argv[a]);
        }
        if (distro == VMHost::DISTRO_DEBIAN) Hypervisor::SetLinuxGuestProfile(LINUX_GUEST_DEBIAN);
        bool ok = VMHost::Start(distro, ram);
        // what the host finds out (missing files, no vt-x, no memory) shows within a second or two: wait
        // for the answer instead of promising a start
        for (int i = 0; ok && i < 100 && VMHost::StartPending(); i++) Scheduler::SleepMs(100);
        for (int i = 0; ok && i < 50 && VMHost::GetState() == VMHost::VMH_STARTING; i++) Scheduler::SleepMs(100);
        if (!ok || VMHost::GetState() == VMHost::VMH_FAILED) {
            KuronoShell::SetExitStatus(1);
            int q = _sa(out, 0, mx, "vm: not started: ");
            q = _sa(out, q, mx, VMHost::LastError());
            return _sa(out, q, mx, "\n");
        }
        int p = _sa(out, 0, mx, "vm: starting ");
        p = _sa(out, p, mx, distro == VMHost::DISTRO_DEBIAN ? "debian" : distro == VMHost::DISTRO_OWN ? "mylinux" : "alpine");
        return _sa(out, p, mx, " in the background (vm status, vm log, vm term, vm run <app>)\n");
    }
    if (_seq(sub, "stop")) {
        if (VMHost::GetState() == VMHost::VMH_OFF || VMHost::GetState() == VMHost::VMH_FAILED) return lc_fail(out, mx, "vm stop", nullptr, "no guest is running");
        VMHost::Stop();
        return _sa(out, 0, mx, "vm: asked the guest to shut down (vm state shows when it has)\n");
    }
    // my linux: the installs found on this disk / discard kurono's overlay of the chosen one
    if (_seq(sub, "mylinux")) {
        if (argc >= 3 && _seq(argv[2], "discard")) {
            char m[160];
            int rc = OwnLinux::DiscardOverlayNow(m, sizeof(m));
            if (rc) KuronoShell::SetExitStatus(1);
            int q = _sa(out, 0, mx, "vm mylinux: "); q = _sa(out, q, mx, m); return _sa(out, q, mx, "\n");
        }
        if (argc >= 3 && _seq(argv[2], "deleteold")) {
            char m[160];
            int rc = OwnLinux::DeleteOldOverlay(m, sizeof(m));
            if (rc) KuronoShell::SetExitStatus(1);
            int q = _sa(out, 0, mx, "vm mylinux: "); q = _sa(out, q, mx, m); return _sa(out, q, mx, "\n");
        }
        if (argc >= 3 && (_seq(argv[2], "repair") || _seq(argv[2], "hibernate") || _seq(argv[2], "throwaway") || _seq(argv[2], "fresh") || _seq(argv[2], "present"))) {
            int what = _seq(argv[2], "fresh") || _seq(argv[2], "present") ? OwnLinux::CONF_FRESH
                     : _seq(argv[2], "hibernate") || _seq(argv[2], "throwaway") ? OwnLinux::CONF_HIBERNATE : OwnLinux::CONF_REPAIR;
            OwnLinux::SetConfirm(what, true);
            bool ok = VMHost::Start(VMHost::DISTRO_OWN, 0);
            for (int i = 0; ok && i < 100 && VMHost::StartPending(); i++) Scheduler::SleepMs(100);
            for (int i = 0; ok && i < 50 && VMHost::GetState() == VMHost::VMH_STARTING; i++) Scheduler::SleepMs(100);
            if (!ok || VMHost::GetState() == VMHost::VMH_FAILED) {
                KuronoShell::SetExitStatus(1);
                int q = _sa(out, 0, mx, "vm mylinux: not started: "); q = _sa(out, q, mx, VMHost::LastError()); return _sa(out, q, mx, "\n");
            }
            return _sa(out, 0, mx, "vm: starting mylinux in the background (vm status, vm log)\n");
        }
        if (argc >= 3 && !_seq(argv[2], "status")) return _sa(out, 0, mx, "usage: vm mylinux [status|discard|repair|hibernate|fresh|deleteold]\n");
        return OwnLinux::Report(out, mx);
    }
    if (_seq(sub, "restart")) {
        if (!VMHost::Enabled()) return lc_fail(out, mx, "vm restart", nullptr, "Linux is turned off in Settings > Linux");
        const bool was_off = VMHost::GetState() == VMHost::VMH_OFF || VMHost::GetState() == VMHost::VMH_FAILED;
        VMHost::Restart();
        for (int i = 0; was_off && i < 100 && VMHost::StartPending(); i++) Scheduler::SleepMs(100);
        for (int i = 0; was_off && i < 50 && VMHost::GetState() == VMHost::VMH_STARTING; i++) Scheduler::SleepMs(100);
        if (was_off && VMHost::GetState() == VMHost::VMH_FAILED) return lc_fail(out, mx, "vm restart", nullptr, VMHost::LastError());
        return _sa(out, 0, mx, was_off ? "vm: no guest was running, asked for a start (see vm state)\n"
                                       : "vm: restart asked for (clean shutdown first, forced after 30 s)\n");
    }
    if (_seq(sub, "use")) {
        // the same as choosing the distribution in settings > linux: saved, a running other guest is switched
        if (argc < 3) return _sa(out, 0, mx, "usage: vm use alpine|debian|mylinux\n");
        if (!VMHost::SelectDistro(argv[2])) { int q = _sa(out, 0, mx, "vm: "); q = _sa(out, q, mx, VMHost::LastError()); return _sa(out, q, mx, "\n"); }
        return _sa(out, 0, mx, "vm: distribution saved; a different running guest is shut down cleanly and the chosen one starts\n");
    }
    if (_seq(sub, "term") && argc >= 3 && _seq(argv[2], "new")) {
        // a foot window per call, started by the guest agent once it is up (the vm starts if it is off)
        char cmd[200]; int ci = 0;
        for (int a = 3; a < argc && ci < 190; a++) {
            if (a > 3) cmd[ci++] = ' ';
            for (const char* w = argv[a]; *w && ci < 195; w++) cmd[ci++] = *w;
        }
        cmd[ci] = 0;
        if (!LinuxSettings::LaunchTerminal(cmd[0] ? cmd : nullptr)) {
            KuronoShell::SetExitStatus(1);
            return _sa(out, 0, mx, VMHost::Enabled() ? "vm: too many Linux terminals are waiting to open\n" : "vm: Linux is turned off in Settings > Linux\n");
        }
        return _sa(out, 0, mx, VMHost::AgentReady() ? "vm: opening a new Linux terminal\n"
                                                    : "vm: starting Linux, the terminal opens when its agent is up\n");
    }
    if (_seq(sub, "term")) { AlpineTerminal::Open(); return _sa(out, 0, mx, "vm: Linux terminal opened\n"); }
    if (_seq(sub, "kill")) {
        if (VMHost::GetState() == VMHost::VMH_OFF || VMHost::GetState() == VMHost::VMH_FAILED) return lc_fail(out, mx, "vm kill", nullptr, "no guest is running");
        VMHost::Kill();
        return _sa(out, 0, mx, "vm: asked for the guest to be torn down\n");
    }
    if (_seq(sub, "state")) { return VMHost::Status(out, mx); }
    if (_seq(sub, "exits")) { Hypervisor::VcpuStats(); return _sa(out, 0, mx, "logged\n"); }   // test: one [vcpu] line with exit reasons
    if (_seq(sub, "log")) {
        // the tail of the guest console (default 4 kb)
        int want = (argc > 2) ? _atoi(argv[2]) : 4096;
        if (want < 64) want = 64;
        if (want > mx - 64) want = mx - 64;
        uint64_t head = VMHost::ConsoleHead();
        uint64_t cur = head > (uint64_t)want ? head - (uint64_t)want : 0;
        static char tmp[8192];
        int p = 0, n;
        while (p < mx - 64 && (n = VMHost::ConsoleRead(&cur, tmp, (int)sizeof(tmp))) > 0) {
            for (int i = 0; i < n && p < mx - 64; i++) {
                char c = tmp[i];
                if (c == '\r' || c == 0x1B) continue;
                out[p++] = c;
            }
        }
        out[p] = 0;
        return p;
    }
    if (_seq(sub, "send")) {      // type a line into the guest console
        char line[240]; int li = 0;
        for (int a = 2; a < argc && li < 230; a++) {
            if (a > 2) line[li++] = ' ';
            for (const char* w = argv[a]; *w && li < 235; w++) line[li++] = *w;
        }
        line[li++] = '\n';
        if (VMHost::GetState() != VMHost::VMH_RUNNING) return lc_fail(out, mx, "vm send", nullptr, "no guest is running, nothing sent");
        VMHost::ConsoleWrite(line, li);
        return _sa(out, 0, mx, "sent\n");
    }
    if (_seq(sub, "agent")) {     // one line to the guest agent
        char line[180]; int li = 0;
        for (int a = 2; a < argc && li < 170; a++) {
            if (a > 2) line[li++] = ' ';
            for (const char* w = argv[a]; *w && li < 175; w++) line[li++] = *w;
        }
        line[li] = 0;
        if (!VMHost::AgentReady()) return _sa(out, 0, mx, "vm: guest agent not connected\n");
        if (!VMHost::AgentSend(line)) return lc_fail(out, mx, "vm agent", nullptr, "could not send to the guest agent");
        char last[160]; VMHost::AgentLastLine(last, sizeof(last));
        int p = _sa(out, 0, mx, "sent; last agent reply: ");
        p = _sa(out, p, mx, last);
        return _sa(out, p, mx, "\n");
    }
    if (_seq(sub, "mirror")) {
        bool on = argc > 2 && _seq(argv[2], "on");
        VMHost::SetLogMirror(on);
        return _sa(out, 0, mx, on ? "vm: guest console mirrored to the serial log\n" : "vm: console mirror off\n");
    }

    if (_seq(sub, "boot-debian")) {
        if (Hypervisor::IsOwned()) return _sa(out, 0, mx, "vm: the background vm owns the hypervisor (vm stop first)\n");
        if (!_guest_tools_enabled()) {
            return _sa(out, 0, mx, "boot-debian: Linux guest tools are disabled. Use Settings > Linux.\n");
        }
        Hypervisor::SetLinuxGuestProfile(LINUX_GUEST_DEBIAN);
        int p = 0;

        uint32_t max_exits = 250000;
        if (argc > 2) max_exits = (uint32_t)_atoi(argv[2]);
        if (max_exits == 0) max_exits = 250000;

        p = _sa(out, p, mx, "boot-debian: Booting embedded Debian minbase (");
        p = _sau(out, p, mx, max_exits);
        p = _sa(out, p, mx, " max exits)...\n");

        bool ok = Hypervisor::BootDebianWithExtraction(max_exits);
        p = _sa(out, p, mx, ok ? "Debian Linux booted successfully.\n" : "Debian Linux boot failed.\n");

        int loglen = Hypervisor::GetDebianBootLogLen();
        if (loglen > 0) {
            p = _sa(out, p, mx, "\n--- Debian Boot Log (");
            p = _sai(out, p, mx, loglen);
            p = _sa(out, p, mx, " bytes) ---\n");
            const char* log = Hypervisor::GetDebianBootLog();
            int copy = loglen;
            if (p + copy >= mx - 64) copy = mx - p - 64;
            for (int i = 0; i < copy && p < mx - 1; i++) out[p++] = log[i];
            out[p] = 0;
            p = _sa(out, p, mx, "\n--- End Boot Log ---\n");
        }
        return p;
    }

    if (_seq(sub, "boot-test")) {
        if (Hypervisor::IsOwned()) return _sa(out, 0, mx, "vm: the background vm owns the hypervisor (vm stop first)\n");
        int p = 0;

        // initialize hypervisor if needed
        if (Hypervisor::GetState() == VM_STATE_UNINITIALIZED ||
            Hypervisor::GetState() == VM_STATE_DESTROYED) {
            Hypervisor::Init();
        }

        // destroy any existing vm
        if (Hypervisor::GetState() != VM_STATE_UNINITIALIZED) {
            Hypervisor::DestroyVM();
        }

        // create vm with minimal ram
        VMConfig cfg;
        cfg.SetDefaults();
        cfg.ram_mb = 4;
        cfg.enable_disk = false;

        if (!Hypervisor::CreateVM(cfg)) {
            p = _sa(out, p, mx, "boot-test: VM creation failed\n");
            p = _sa(out, p, mx, "  Hardware virtualization may not be available.\n");
            p = _sa(out, p, mx, "  The hypervisor requires Intel VT-x or AMD-V.\n");

            KuronoShell::SetExitStatus(1);
            return p;
        }

        p = _sa(out, p, mx, "boot-test: VM created (4 MB RAM)\n");

        // load tiny guest code into guest memory at address 0x7c00
        // (this would be loaded by linuxbootloader for real kernels)
        uint8_t* guest_base = GuestMemoryManager::GetLowRAM();
        if (guest_base) {
            // 0x7c00 is the usual bios boot sector address, so the tiny guest goes there.
            memcpy(guest_base + 0x7C00, tiny_guest_code, sizeof(tiny_guest_code));
            p = _sa(out, p, mx, "boot-test: Guest code loaded at 0x7C00\n");
        } else {
            KuronoShell::SetExitStatus(1);
            return _sa(out, p, mx, "boot-test: no guest memory, nothing was run\n");
        }

        p = _sa(out, p, mx, "boot-test: Running guest (max 1000 exits)...\n");
        VMState result = Hypervisor::RunVM(1000);

        if (Hypervisor::HasSerialOutput()) {
            p = _sa(out, p, mx, "--- Guest Serial Output ---\n");
            p += Hypervisor::ReadSerialOutput(out + p, mx - p - 64);
            out[p] = 0;
            p = _sa(out, p, mx, "\n--- End Serial Output ---\n");
        } else {
            p = _sa(out, p, mx, "(no serial output captured)\n");
        }

        p = _sa(out, p, mx, "boot-test: VM ");
        switch (result) {
            case VM_STATE_HALTED:    p = _sa(out, p, mx, "halted (clean exit)");  break;
            case VM_STATE_CRASHED:   p = _sa(out, p, mx, "crashed");              break;
            default:                 p = _sa(out, p, mx, "stopped");              break;
        }
        p = _sac(out, p, mx, '\n');

        // show stats
        const VMStats& st = Hypervisor::GetStats();
        p = _sa(out, p, mx, "  Exits: ");
        p = _sau(out, p, mx, st.total_exits);
        p = _sa(out, p, mx, ", I/O: ");
        p = _sau(out, p, mx, st.io_exits);
        p = _sa(out, p, mx, ", Serial TX: ");
        p = _sau(out, p, mx, st.serial_bytes_tx);
        p = _sac(out, p, mx, '\n');

        return p;
    }

    int p = _sa(out, 0, mx, "vm: unknown subcommand '");
    p = _sa(out, p, mx, sub);
    p = _sa(out, p, mx, "'. Use 'vm' for help.\n");
    return p;
}

int LinuxCmds::cmd_debian(KuronoShell* sh, int argc, const char** argv,
                           char* out, int mx) {
    (void)sh;

    if (!_guest_tools_enabled()) {
        return _sa(out, 0, mx, "Debian guest is disabled. Enable Linux Guest Integration in Settings > Linux.\n");
    }
    if (!_guest_is_debian()) {
        return _sa(out, 0, mx, "Debian guest is not selected. Switch the Linux distro to Debian in Settings > Linux.\n");
    }

    const char* sub = argc > 1 ? argv[1] : "status";
    int p = 0;
    if (_seq(sub, "status")) {
        p = _sa(out, p, mx, "Debian Linux Guest VM\n\n");
        p = _sa(out, p, mx, "Rootfs: ");
        p = _sa(out, p, mx, debian_rootfs_available() ? "embedded\n" : "missing\n");
        p = _sa(out, p, mx, "Booted: ");
        p = _sa(out, p, mx, Hypervisor::IsDebianBooted() ? "yes\n" : "no\n");
        p = _sa(out, p, mx, "State:  ");
        switch (Hypervisor::GetState()) {
            case VM_STATE_UNINITIALIZED: p = _sa(out, p, mx, "UNINITIALIZED"); break;
            case VM_STATE_CREATED:       p = _sa(out, p, mx, "CREATED");       break;
            case VM_STATE_RUNNING:       p = _sa(out, p, mx, "RUNNING");       break;
            case VM_STATE_PAUSED:        p = _sa(out, p, mx, "PAUSED");        break;
            case VM_STATE_HALTED:        p = _sa(out, p, mx, "HALTED");        break;
            case VM_STATE_CRASHED:       p = _sa(out, p, mx, "CRASHED");       break;
            case VM_STATE_REBOOTING:     p = _sa(out, p, mx, "REBOOTING");     break;
            case VM_STATE_DESTROYED:     p = _sa(out, p, mx, "DESTROYED");     break;
        }
        p = _sac(out, p, mx, '\n');
        p = _sa(out, p, mx, "Log:    ");
        p = _sai(out, p, mx, Hypervisor::GetDebianBootLogLen());
        p = _sa(out, p, mx, " bytes\n\n");
        p = _sa(out, p, mx, "Commands:\n");
        p = _sa(out, p, mx, "  debian boot         Boot Debian minbase\n");
        p = _sa(out, p, mx, "  debian exec <cmd>   Run command in Debian\n");
        p = _sa(out, p, mx, "  debian log          Show boot log\n");
        p = _sa(out, p, mx, "  debian run [N]      Run more VM cycles\n");
        p = _sa(out, p, mx, "  debian serial       Read live serial output\n");
        p = _sa(out, p, mx, "  debian shutdown     Destroy Debian VM\n");
        return p;
    }
    if (_seq(sub, "plan") || _seq(sub, "rootfs")) {
        p = _sa(out, p, mx, "Debian minbase rootfs plan\n\n");
        p = _sa(out, p, mx, "1. Run 'make debian-rootfs' on the host to build Debian/debian-minbase.ext4\n");
        p = _sa(out, p, mx, "2. Rebuild Kurono so the ext4 image is linked into the kernel\n");
        p = _sa(out, p, mx, "3. Boot with 'debian boot' or 'vm boot-debian'\n");
        p = _sa(out, p, mx, "4. Use apt through the guest serial bridge after boot\n");
        return p;
    }
    if (_seq(sub, "boot")) {
        if (!debian_rootfs_available()) {
            p = _sa(out, p, mx, "Debian rootfs is not embedded yet.\n");
            p = _sa(out, p, mx, "Run 'debian plan' for the host build workflow.\n");
            return p;
        }
        uint32_t max_exits = 250000;
        if (argc > 2) max_exits = (uint32_t)_atoi(argv[2]);
        if (max_exits == 0) max_exits = 250000;
        p = _sa(out, p, mx, "Booting Debian Linux...\n");
        bool ok = Hypervisor::BootDebianWithExtraction(max_exits);
        p = _sa(out, p, mx, ok ? "[OK] Debian Linux booted.\n" : "[FAIL] Debian boot failed.\n");
        p = _sa(out, p, mx, "Boot log: ");
        p = _sai(out, p, mx, Hypervisor::GetDebianBootLogLen());
        p = _sa(out, p, mx, " bytes captured\n");
        return p;
    }
    if (_seq(sub, "exec")) {
        if (!Hypervisor::IsDebianBooted() || Hypervisor::GetState() != VM_STATE_RUNNING) {
            return _sa(out, 0, mx, "Debian VM not running. Use 'debian boot' first.\n");
        }
        if (argc < 3) {
            return _sa(out, 0, mx, "Usage: debian exec <command>\n");
        }

        char cmd_buf[512];
        int ci = 0;
        for (int a = 2; a < argc && ci < 500; a++) {
            if (a > 2) cmd_buf[ci++] = ' ';
            const char* w = argv[a];
            while (*w && ci < 500) cmd_buf[ci++] = *w++;
        }
        cmd_buf[ci] = 0;

        p = _sa(out, p, mx, ">>> ");
        p = _sa(out, p, mx, cmd_buf);
        p = _sac(out, p, mx, '\n');

        char result[4096];
        int n = Hypervisor::DebianExec(cmd_buf, result, (int)sizeof(result) - 1);
        if (n > 0) {
            result[n] = 0;
            int copy = n;
            if (p + copy >= mx - 32) copy = mx - p - 32;
            for (int i = 0; i < copy && p < mx - 1; i++) out[p++] = result[i];
            out[p] = 0;
            if (result[n - 1] != '\n') p = _sac(out, p, mx, '\n');
        } else {
            p = _sa(out, p, mx, "(no output)\n");
        }
        return p;
    }
    if (_seq(sub, "serial")) {
        if (!Hypervisor::HasSerialOutput()) {
            return _sa(out, 0, mx, "(no Debian serial output)\n");
        }
        p = _sa(out, p, mx, "--- Debian COM1 ---\n");
        p += Hypervisor::ReadSerialOutput(out + p, mx - p - 32);
        out[p] = 0;
        p = _sa(out, p, mx, "\n--- End ---\n");
        return p;
    }
    if (_seq(sub, "log")) {
        int loglen = Hypervisor::GetDebianBootLogLen();
        if (loglen == 0) {
            return _sa(out, 0, mx, "(no boot log - boot Debian first)\n");
        }
        p = _sa(out, p, mx, "--- Debian Boot Log (");
        p = _sai(out, p, mx, loglen);
        p = _sa(out, p, mx, " bytes) ---\n");
        const char* log = Hypervisor::GetDebianBootLog();
        int copy = loglen;
        if (p + copy >= mx - 32) copy = mx - p - 32;
        for (int i = 0; i < copy && p < mx - 1; i++) out[p++] = log[i];
        out[p] = 0;
        p = _sa(out, p, mx, "\n--- End ---\n");
        return p;
    }
    if (_seq(sub, "run")) {
        if (!Hypervisor::IsDebianBooted()) {
            return _sa(out, 0, mx, "Debian not booted. Use 'debian boot' first.\n");
        }
        uint32_t cycles = 10000;
        if (argc > 2) cycles = (uint32_t)_atoi(argv[2]);
        if (cycles == 0) cycles = 10000;

        VMState st = Hypervisor::RunDebianCycles(cycles);
        p = _sa(out, p, mx, "Ran ");
        p = _sau(out, p, mx, cycles);
        p = _sa(out, p, mx, " cycles. VM state: ");
        switch (st) {
            case VM_STATE_RUNNING: p = _sa(out, p, mx, "RUNNING"); break;
            case VM_STATE_HALTED:  p = _sa(out, p, mx, "HALTED");  break;
            case VM_STATE_CRASHED: p = _sa(out, p, mx, "CRASHED"); break;
            default:               p = _sa(out, p, mx, "OTHER");   break;
        }
        p = _sac(out, p, mx, '\n');
        if (Hypervisor::HasSerialOutput()) {
            p = _sa(out, p, mx, "--- New Serial Output ---\n");
            p += Hypervisor::ReadSerialOutput(out + p, mx - p - 32);
            out[p] = 0;
            p = _sa(out, p, mx, "\n--- End ---\n");
        }
        return p;
    }
    if (_seq(sub, "shutdown")) {
        if (Hypervisor::GetState() != VM_STATE_UNINITIALIZED && Hypervisor::GetState() != VM_STATE_DESTROYED) {
            Hypervisor::DestroyVM();
            return _sa(out, 0, mx, "Debian guest VM state cleared.\n");
        }
        return _sa(out, 0, mx, "Debian guest is not running.\n");
    }

    p = _sa(out, p, mx, "debian: unknown subcommand '");
    p = _sa(out, p, mx, sub);
    p = _sa(out, p, mx, "'. Use 'debian status' for help.\n");
    return p;
}

int LinuxCmds::cmd_apt(KuronoShell* sh, int argc, const char** argv,
                       char* out, int mx) {
    (void)sh;
    if (!_guest_tools_enabled()) {
        return _sa(out, 0, mx, "apt: Linux guest integration is disabled.\n");
    }
    if (!_guest_is_debian()) {
        return _sa(out, 0, mx, "apt: Debian is not the selected guest profile. Switch it in Settings > Linux.\n");
    }
    if (!debian_rootfs_available()) {
        return _sa(out, 0, mx, "apt: Debian rootfs is not embedded yet. Build it first with 'make debian-rootfs'.\n");
    }
    if (!Hypervisor::IsDebianBooted() || Hypervisor::GetState() != VM_STATE_RUNNING) {
        return _sa(out, 0, mx, "apt: Debian VM not running. Use 'debian boot' first.\n");
    }
    if (argc < 2) {
        int p = 0;
        p = _sa(out, p, mx, "Debian Package Manager (via guest serial)\n\n");
        p = _sa(out, p, mx, "Usage: apt update | apt install <pkg> | apt remove <pkg> | apt search <term>\n");
        return p;
    }

    char cmd_buf[512];
    int ci = 0;
    const char* prefix = "apt ";
    while (*prefix && ci < 500) cmd_buf[ci++] = *prefix++;
    for (int a = 1; a < argc && ci < 500; a++) {
        if (a > 1) cmd_buf[ci++] = ' ';
        const char* w = argv[a];
        while (*w && ci < 500) cmd_buf[ci++] = *w++;
    }
    cmd_buf[ci] = 0;

    int p = 0;
    p = _sa(out, p, mx, ">>> ");
    p = _sa(out, p, mx, cmd_buf);
    p = _sac(out, p, mx, '\n');

    char result[4096];
    int n = Hypervisor::DebianExec(cmd_buf, result, (int)sizeof(result) - 1);
    if (n > 0) {
        result[n] = 0;
        int copy = n;
        if (p + copy >= mx - 32) copy = mx - p - 32;
        for (int i = 0; i < copy && p < mx - 1; i++) out[p++] = result[i];
        out[p] = 0;
        if (result[n - 1] != '\n') p = _sac(out, p, mx, '\n');
    } else {
        p = _sa(out, p, mx, "(no output from apt)\n");
    }
    return p;
}