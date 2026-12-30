#include "pkgmgr.h"
#include "../security/admin.h"
#include "../fs/pathbuf.h"
#include "../shell/clistyle.h"
#include "kpkg_repo.h"
#include "../shell/shell.h"
#include "../fs/kvfs.h"
#include "../fs/datafs.h"
#include "../fs/vfs_walk.h"   // mount-aware tree removal for /apps
#include "../drivers/serial.h"
#include "../drivers/e1000.h"
#include "../drivers/timer.h"
#include "../kernel/heap.h"
#include "../net/network.h"
#include "../net/tcpip.h"
#include "../system/gpu_driver_installer.h"
#include "../system/system_update.h"
#include "../system/kpkg_daemon.h"   // background (non-blocking) install routing
#include "../virt/debian_data.h"
#include "../ui/notification.h"
#include "../drivers/disklog.h"   // FIREFOX.TAR root file install source
#include "../system/ui_config.h"  // firefox.next
#include "../kernel/pmm.h"
#include "../fs/persist.h"           // claude install: volume store
#include "../kernel/userspace.h"     // kfetch runs as a ring 3 helper
#include "../kernel/elf_loader.h"
#include "../linux/linux_syscall.h"
#include "../proc/scheduler.h"
#include "../system/claude_host.h"
#include "../system/opencode_host.h"   // kpkg install opencode
#include "../store/store_inflate.h"    // its release is a tar.gz
#include "../kernel/taskmem.h"   // kurono.taskmem=1 frame charges

Package PackageManager::packages[PKG_MAX_PACKAGES];
int PackageManager::package_count = 0;

static const char* PKG_REPOSITORY_HOST = "kurono.satorut.com";
static const char* PKG_INDEX_PATH = "/packages/index.json";
// Legacy Debian-style fallback paths (kept for compatibility):
static const char* PKG_REPOSITORY_PATHS[] = {
    "/packages/Packages",
    "/repo/Packages",
    "/dists/stable/main/binary-amd64/Packages",
    "/Packages"
};
static const int PKG_REPOSITORY_PATH_COUNT =
    (int)(sizeof(PKG_REPOSITORY_PATHS) / sizeof(PKG_REPOSITORY_PATHS[0]));
static const uint32_t PKG_REPOSITORY_IP_FALLBACKS[] = {
    // origin box that actually serves /packages/* (apache, additive web root).
    // kurono.satorut.com now resolves to a cloudflare-fronted spa that 404s the
    // package paths, so we try the origin ip first.
    (((uint32_t)38 << 24) | ((uint32_t)49 << 16) |
     ((uint32_t)215 << 8) | (uint32_t)151),
    (((uint32_t)104 << 24) | ((uint32_t)21 << 16) |
     ((uint32_t)44 << 8) | (uint32_t)39),
    (((uint32_t)172 << 24) | ((uint32_t)67 << 16) |
     ((uint32_t)194 << 8) | (uint32_t)167)
};
static const int PKG_REPOSITORY_IP_FALLBACK_COUNT =
    (int)(sizeof(PKG_REPOSITORY_IP_FALLBACKS) / sizeof(PKG_REPOSITORY_IP_FALLBACKS[0]));
// repository fetch buffer, 16 MB, so that larger .tar and .tar.gz packages (and Packages
// indexes for big repos) come back in a single phttp_get(). A 108 MB Debian rootfs does not fit,
// so that one needs a streaming download.
static const int PKG_HTTP_BUFFER_MAX = 16 * 1024 * 1024;

static bool pkg_repo_synced = false;
static bool pkg_last_sync_ok = false;
static char pkg_last_sync_message[160] = "Repository not synced yet.";

static int plen(const char* s) { int n = 0; while (s && s[n]) n++; return n; }
static void pcpy(char* d, const char* s, int m) {
    int i = 0;
    if (!d || m < 1) return;
    while (s && s[i] && i < m - 1) { d[i] = s[i]; i++; }
    d[i] = 0;
}
static bool peq(const char* a, const char* b) {
    while (a && b && *a && *b) { if (*a != *b) return false; a++; b++; }
    return a && b && *a == 0 && *b == 0;
}
static int pa(char* b, int p, int m, const char* s) {
    while (s && *s && p < m - 1) b[p++] = *s++;
    b[p] = 0;
    return p;
}
static int pac(char* b, int p, int m, char c) {
    if (p < m - 1) {
        b[p++] = c;
        b[p] = 0;
    }
    return p;
}
static int pai(char* b, int p, int m, unsigned int v) {
    if (v == 0) return pac(b, p, m, '0');
    char t[12];
    int ti = 0;
    while (v > 0) { t[ti++] = '0' + (v % 10); v /= 10; }
    while (ti > 0) p = pac(b, p, m, t[--ti]);
    return p;
}
static int phex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static bool pcontains(const char* haystack, const char* needle) {
    int hl = plen(haystack), nl = plen(needle);
    if (nl == 0 || hl < nl) return false;
    for (int i = 0; i <= hl - nl; i++) {
        bool match = true;
        for (int j = 0; j < nl; j++) {
            char a = haystack[i + j], b = needle[j];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) { match = false; break; }
        }
        if (match) return true;
    }
    return false;
}
static void ptrim(char* s) {
    if (!s) return;
    int start = 0;
    while (s[start] == ' ' || s[start] == '\t') start++;
    int len = plen(s + start);
    for (int i = 0; i <= len; i++) s[i] = s[start + i];
    int end = plen(s);
    while (end > 0 && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r')) {
        s[--end] = 0;
    }
}
static unsigned int patoi(const char* s) {
    unsigned int value = 0;
    while (s && *s >= '0' && *s <= '9') {
        value = value * 10u + (unsigned int)(*s - '0');
        s++;
    }
    return value;
}
static bool pip_eq(uint32_t a, uint32_t b) {
    return a == b;
}
static bool pip_contains(const uint32_t* ips, int count, uint32_t ip) {
    for (int i = 0; i < count; i++) {
        if (pip_eq(ips[i], ip)) return true;
    }
    return false;
}
static void pformat_ip(uint32_t ip, char* out, int max) {
    int p = 0;
    p = pai(out, p, max, (ip >> 24) & 0xFFu);
    p = pac(out, p, max, '.');
    p = pai(out, p, max, (ip >> 16) & 0xFFu);
    p = pac(out, p, max, '.');
    p = pai(out, p, max, (ip >> 8) & 0xFFu);
    p = pac(out, p, max, '.');
    p = pai(out, p, max, ip & 0xFFu);
}
static int pbuild_connect_targets(const char* host, uint32_t* ips, int max_ips) {
    int count = 0;
    if (!ips || max_ips <= 0) return 0;

    IPv4Address resolved;
    if (host && host[0] && Network::Resolve(host, &resolved)) {
        uint32_t live_ip = TCPStack::MakeIP(resolved.bytes[0], resolved.bytes[1],
                                            resolved.bytes[2], resolved.bytes[3]);
        ips[count++] = live_ip;
    }

    for (int i = 0; i < PKG_REPOSITORY_IP_FALLBACK_COUNT && count < max_ips; i++) {
        uint32_t fallback_ip = PKG_REPOSITORY_IP_FALLBACKS[i];
        if (!pip_contains(ips, count, fallback_ip)) {
            ips[count++] = fallback_ip;
        }
    }
    return count;
}
static void pset_sync_message(const char* msg) {
    pcpy(pkg_last_sync_message, msg, (int)sizeof(pkg_last_sync_message));
    SerialLogger::Log("[kpkg:msg] ");
    SerialLogger::Log(pkg_last_sync_message);
    SerialLogger::Log("\r\n");
}
static void pset_sync_message_http(const char* prefix, int status, const char* path) {
    char msg[160];
    int p = 0;
    p = pa(msg, p, sizeof(msg), prefix);
    p = pa(msg, p, sizeof(msg), " HTTP ");
    p = pai(msg, p, sizeof(msg), (unsigned int)status);
    p = pa(msg, p, sizeof(msg), " from ");
    p = pa(msg, p, sizeof(msg), path);
    pset_sync_message(msg);
}
static int pfind_header_end(const char* data, int len) {
    for (int i = 0; i + 3 < len; i++) {
        if (data[i] == '\r' && data[i + 1] == '\n' && data[i + 2] == '\r' && data[i + 3] == '\n') {
            return i + 4;
        }
    }
    return -1;
}
static int pdecode_chunked(const char* src, int src_len, char* dst, int dst_max) {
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
            int hv = phex(src[sp]);
            if (hv < 0) return -1;
            chunk_size = (chunk_size << 4) | hv;
            saw_digit = true;
            sp++;
        }
        if (!saw_digit) return -1;
        if (chunk_size == 0) return dp;
        if (sp + chunk_size > src_len) return -1;

        int copy = chunk_size;
        if (dp + copy > dst_max - 1) copy = dst_max - 1 - dp;
        if (copy > 0) {
            memcpy(dst + dp, src + sp, copy);
            dp += copy;
        }
        sp += chunk_size;
        if (sp + 1 < src_len && src[sp] == '\r' && src[sp + 1] == '\n') sp += 2;
    }
    return dp;
}

static bool pends_with(const char* str, const char* suffix) {
    int sl = plen(str), tl = plen(suffix);
    if (tl == 0 || sl < tl) return false;
    return peq(str + sl - tl, suffix);
}

static uint32_t pread_u32_le(const uint8_t* data) {
    return (uint32_t)data[0] |
           ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) |
           ((uint32_t)data[3] << 24);
}

static void pbasename_stem(const char* path, char* out, int max_out) {
    const char* leaf = path;
    for (const char* p = path; p && *p; p++) {
        if (*p == '/' || *p == '\\') leaf = p + 1;
    }

    int n = 0;
    while (leaf[n] && leaf[n] != '.' && n < max_out - 1) {
        out[n] = leaf[n];
        n++;
    }
    out[n] = 0;
}

static bool pkro_safe_rel_path(const char* path) {
    if (!path || !path[0]) return false;
    if (path[0] == '/' || path[0] == '\\') return false;

    int seg_len = 0;
    char seg[KVFS_MAX_NAME];
    for (int i = 0;; i++) {
        char ch = path[i];
        if (ch == '\\' || ch == ':' ) return false;
        if (ch == '/' || ch == 0) {
            seg[seg_len] = 0;
            if (seg_len == 0) return false;
            if (peq(seg, ".") || peq(seg, "..")) return false;
            seg_len = 0;
            if (ch == 0) break;
            continue;
        }
        if (seg_len >= KVFS_MAX_NAME - 1) return false;
        seg[seg_len++] = ch;
    }
    return true;
}

static void pdirname(const char* path, char* out, int max_out) {
    pcpy(out, path, max_out);
    int len = plen(out);
    while (len > 1 && out[len - 1] != '/') len--;
    if (len <= 1) {
        out[0] = '/';
        out[1] = 0;
        return;
    }
    out[len - 1] = 0;
}

struct KroManifestInfo {
    char app_name[PKG_MAX_NAME];
    PathBuf app_entry;
    char app_version[16];
    char app_author[64];
};

static void pkro_init_manifest(KroManifestInfo* info) {
    if (!info) return;
    info->app_name[0] = 0;
    pcpy(info->app_entry, "main.kcl", KVFS_MAX_PATH);
    pcpy(info->app_version, "1.0.0", (int)sizeof(info->app_version));
    info->app_author[0] = 0;
}

static bool pkro_manifest_value(const char* manifest, const char* key, char* out, int out_max) {
    if (!manifest || !key || !out || out_max < 2) return false;

    int key_len = plen(key);
    const char* cursor = manifest;
    while (*cursor) {
        while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' || *cursor == '\n') cursor++;
        if (*cursor == '#') {
            while (*cursor && *cursor != '\n') cursor++;
            continue;
        }

        const char* keyword = nullptr;
        if (cursor[0] == 's' && cursor[1] == 'e' && cursor[2] == 't' &&
            (cursor[3] == ' ' || cursor[3] == '\t')) {
            keyword = cursor + 3;
        } else if (cursor[0] == 'l' && cursor[1] == 'e' && cursor[2] == 't' &&
                   (cursor[3] == ' ' || cursor[3] == '\t')) {
            keyword = cursor + 3;
        }

        if (!keyword) {
            while (*cursor && *cursor != '\n') cursor++;
            continue;
        }

        cursor = keyword;
        while (*cursor == ' ' || *cursor == '\t') cursor++;
        bool key_match = true;
        for (int i = 0; i < key_len; i++) {
            if (cursor[i] != key[i]) {
                key_match = false;
                break;
            }
        }
        if (!key_match || !(cursor[key_len] == 0 || cursor[key_len] == ' ' ||
                            cursor[key_len] == '\t' || cursor[key_len] == '=' ||
                            cursor[key_len] == '\r' || cursor[key_len] == '\n')) {
            while (*cursor && *cursor != '\n') cursor++;
            continue;
        }

        cursor += key_len;
        while (*cursor == ' ' || *cursor == '\t') cursor++;
        if (*cursor == '=') cursor++;
        while (*cursor == ' ' || *cursor == '\t') cursor++;

        int n = 0;
        if (*cursor == '"' || *cursor == '\'') {
            char quote = *cursor++;
            while (*cursor && *cursor != quote && n < out_max - 1) out[n++] = *cursor++;
        } else {
            while (*cursor && *cursor != '\n' && *cursor != '\r' && *cursor != '#' &&
                   *cursor != ' ' && *cursor != '\t' && n < out_max - 1) {
                out[n++] = *cursor++;
            }
        }
        out[n] = 0;
        return n > 0;
    }

    return false;
}

// the name becomes a directory under /apps that is emptied first: ".." was the
// whole tree, and alpine holds every store app
static bool pkro_safe_app_name(const char* n) {
    if (n[0] == '.' || peq(n, "alpine")) return false;
    for (int i = 0; n[i]; i++) if (n[i] == '/' || (unsigned char)n[i] < 32) return false;
    return true;
}

static bool pkro_scan_archive(const uint8_t* payload, int payload_len, const char* source_path,
                              KroManifestInfo* info, char* err, int err_max) {
    pkro_init_manifest(info);

    if (!payload || payload_len < 12) {
        pcpy(err, "kro archive is too small.", err_max);
        return false;
    }
    if (!(payload[0] == 'K' && payload[1] == 'R' && payload[2] == 'O' && payload[3] == '1')) {
        pcpy(err, "file is not a valid .kro archive.", err_max);
        return false;
    }
    if (!(payload[payload_len - 4] == 'E' && payload[payload_len - 3] == 'N' &&
          payload[payload_len - 2] == 'D' && payload[payload_len - 1] == 'K')) {
        pcpy(err, "kro footer is missing.", err_max);
        return false;
    }

    uint32_t entry_count = pread_u32_le(payload + 4);
    int pos = 8;
    bool have_manifest = false;

    for (uint32_t entry = 0; entry < entry_count; entry++) {
        if (pos + 8 > payload_len - 4) {
            pcpy(err, "kro entry header is truncated.", err_max);
            return false;
        }

        uint32_t name_len = pread_u32_le(payload + pos);
        pos += 4;
        if (name_len == 0 || name_len >= KVFS_MAX_PATH || pos + (int)name_len + 4 > payload_len - 4) {
            pcpy(err, "kro entry name is invalid.", err_max);
            return false;
        }

        PathBuf entry_name;
        if (!entry_name.ok()) { pcpy(err, "Not enough memory.", err_max); return false; }
        for (uint32_t i = 0; i < name_len; i++) entry_name[i] = (char)payload[pos + i];
        entry_name[name_len] = 0;
        pos += (int)name_len;

        uint32_t data_len = pread_u32_le(payload + pos);
        pos += 4;
        if (data_len > (uint32_t)(payload_len - 4 - pos)) {   // unsigned: a huge length went negative
            pcpy(err, "kro entry payload is truncated.", err_max);
            return false;
        }

        if (!pkro_safe_rel_path(entry_name)) {
            pcpy(err, "kro archive contains an unsafe entry path.", err_max);
            return false;
        }

        if (peq(entry_name, "manifest.kcl") || pends_with(entry_name, "/manifest.kcl")) {
            int copy_len = (int)data_len;
            if (copy_len > 2047) copy_len = 2047;
            char manifest_buf[2048];
            for (int i = 0; i < copy_len; i++) manifest_buf[i] = (char)payload[pos + i];
            manifest_buf[copy_len] = 0;

            pkro_manifest_value(manifest_buf, "app_name", info->app_name, (int)sizeof(info->app_name));
            pkro_manifest_value(manifest_buf, "app_entry", info->app_entry, KVFS_MAX_PATH);
            pkro_manifest_value(manifest_buf, "app_version", info->app_version, (int)sizeof(info->app_version));
            pkro_manifest_value(manifest_buf, "app_author", info->app_author, (int)sizeof(info->app_author));
            have_manifest = true;
        }

        pos += (int)data_len;
    }

    if (!have_manifest) {
        pcpy(err, "kro archive is missing manifest.kcl.", err_max);
        return false;
    }
    if (!info->app_name[0]) pbasename_stem(source_path, info->app_name, (int)sizeof(info->app_name));
    if (!info->app_name[0]) {
        pcpy(err, "kro manifest is missing app_name.", err_max);
        return false;
    }
    if (!pkro_safe_app_name(info->app_name)) {
        pcpy(err, "kro manifest app_name is not allowed.", err_max);
        return false;
    }
    if (!pkro_safe_rel_path(info->app_entry)) {
        pcpy(err, "kro manifest app_entry is invalid.", err_max);
        return false;
    }
    return true;
}

static bool pkro_extract_archive(const uint8_t* payload, int payload_len, const char* dest_root,
                                 char* err, int err_max) {
    (void)payload_len;
    if (KVFS::Exists(dest_root)) VfsWalk::RmTree(dest_root);
    KVFS::Mkdirs(dest_root);

    uint32_t entry_count = pread_u32_le(payload + 4);
    int pos = 8;
    for (uint32_t entry = 0; entry < entry_count; entry++) {
        uint32_t name_len = pread_u32_le(payload + pos);
        pos += 4;

        PathBuf entry_name;
        PathBuf full_path;
        PathBuf parent;
        if (!entry_name.ok() || !full_path.ok() || !parent.ok()) { pcpy(err, "Not enough memory.", err_max); return false; }
        for (uint32_t i = 0; i < name_len; i++) entry_name[i] = (char)payload[pos + i];
        entry_name[name_len] = 0;
        pos += (int)name_len;

        uint32_t data_len = pread_u32_le(payload + pos);
        pos += 4;

        int fp = 0;
        fp = pa(full_path, fp, KVFS_MAX_PATH, dest_root);
        if (fp == 0 || full_path[fp - 1] != '/') fp = pac(full_path, fp, KVFS_MAX_PATH, '/');
        fp = pa(full_path, fp, KVFS_MAX_PATH, entry_name);

        pdirname(full_path, parent, KVFS_MAX_PATH);
        KVFS::Mkdirs(parent);
        if (KVFS::WriteFile(full_path, payload + pos, data_len) < 0) {
            pcpy(err, "failed to extract a .kro archive entry.", err_max);
            return false;
        }

        pos += (int)data_len;
    }

    return true;
}

// internal only.
static void phttp_log(const char* msg) {
    SerialLogger::Log("[kpkg:http] ");
    SerialLogger::Log(msg);
    SerialLogger::Log("\r\n");
}
static void phttp_log_ip(const char* msg, uint32_t ip) {
    char ip_text[16];
    pformat_ip(ip, ip_text, (int)sizeof(ip_text));
    SerialLogger::Log("[kpkg:http] ");
    SerialLogger::Log(msg);
    SerialLogger::Log(ip_text);
    SerialLogger::Log("\r\n");
}
static void phttp_log_num(const char* msg, int n) {
    SerialLogger::Log("[kpkg:http] ");
    SerialLogger::Log(msg);
    SerialLogger::LogDec(n);
    SerialLogger::Log("\r\n");
}

// set while the package worker runs an install, to suppress the inline ui pump. the
// separate gui process already renders the desktop, and a second blit from the worker
// competed for the core and slowed the network. the main-loop install still pumps.
static volatile bool g_kpkg_bg_install = false;
void PackageManager::SetBackgroundInstall(bool on) { g_kpkg_bg_install = on; KpkgRepo::SetBackground(on); }

static bool phttp_get(const char* host, const char* path,
                      char* body_out, int body_max,
                      int* status_out, int* body_len_out) {
    if (!host || !path || !body_out || body_max < 2) {
        pset_sync_message("Package fetch parameters are invalid.");
        return false;
    }
    phttp_log("--- phttp_get begin ---");
    phttp_log(host);
    phttp_log(path);
    if (!TCPStack::IsUp()) {
        if (!E1000::IsDetected()) {
            pset_sync_message("TCP/IP stack unavailable: no supported E1000 NIC detected.");
        } else if (!E1000::IsLinkUp()) {
            pset_sync_message("TCP/IP stack unavailable: E1000 link is down.");
        } else {
            pset_sync_message("TCP/IP stack is unavailable on this boot.");
        }
        return false;
    }

    bool ok = false;
    int sock = -1;
    char* response = (char*)KernelHeap::Alloc(PKG_HTTP_BUFFER_MAX + 1);
    if (!response) {
        pset_sync_message("Not enough heap for HTTP response buffer.");
        return false;
    }

    do {
        uint32_t connect_targets[4];
        int connect_target_count = pbuild_connect_targets(host, connect_targets,
                                                          (int)(sizeof(connect_targets) / sizeof(connect_targets[0])));
        phttp_log_num("resolved connect targets: ", connect_target_count);
        bool connected = false;
        bool socket_alloc_failed = false;
        for (int i = 0; i < connect_target_count; i++) {
            phttp_log_ip("connect target: ", connect_targets[i]);
            sock = TCPStack::Socket(SOCK_STREAM);
            if (sock < 0) {
                phttp_log("no free TCP socket");
                pset_sync_message("No free TCP sockets are available.");
                socket_alloc_failed = true;
                break;
            }
            phttp_log_ip("SYN -> ", connect_targets[i]);
            if (TCPStack::Connect(sock, connect_targets[i], 80)) {
                phttp_log_ip("connect OK: ", connect_targets[i]);
                connected = true;
                break;
            }
            phttp_log_ip("connect FAILED: ", connect_targets[i]);
            TCPStack::Close(sock);
            sock = -1;
        }
        if (!connected) {
            phttp_log("all connect targets failed");
            if (socket_alloc_failed) break;
            char msg[160];
            int mp = 0;
            mp = pa(msg, mp, sizeof(msg), "TCP connect to ");
            mp = pa(msg, mp, sizeof(msg), host);
            if (connect_target_count > 1) {
                mp = pa(msg, mp, sizeof(msg), " failed on all known A records.");
            } else if (connect_target_count == 1) {
                char ip_text[16];
                pformat_ip(connect_targets[0], ip_text, (int)sizeof(ip_text));
                mp = pa(msg, mp, sizeof(msg), " failed at ");
                mp = pa(msg, mp, sizeof(msg), ip_text);
                mp = pac(msg, mp, sizeof(msg), '.');
            } else {
                mp = pa(msg, mp, sizeof(msg), " could not be resolved.");
            }
            pset_sync_message(msg);
            break;
        }

        char request[256];
        int rp = 0;
        rp = pa(request, rp, sizeof(request), "GET ");
        rp = pa(request, rp, sizeof(request), path);
        rp = pa(request, rp, sizeof(request), " HTTP/1.1\r\nHost: ");
        rp = pa(request, rp, sizeof(request), host);
        rp = pa(request, rp, sizeof(request), "\r\nUser-Agent: Kurono-kpkg/1.0\r\nConnection: close\r\nAccept: */*\r\n\r\n");

        if (TCPStack::Send(sock, request, rp) != rp) {
            phttp_log("HTTP GET send FAILED");
            pset_sync_message("TCP send failed while requesting repository data.");
            break;
        }
        phttp_log_num("HTTP GET sent, bytes: ", rp);

        int total = 0;
        bool header_logged = false;
        uint32_t read_start_ms = Timer::GetTicks();
        uint32_t last_progress_ms = read_start_ms;
        uint32_t last_pump_ms = read_start_ms;
        bool recv_aborted = false;
        int prog_emit_anchor = 0;
        while (total < PKG_HTTP_BUFFER_MAX &&
               (uint32_t)(Timer::GetTicks() - last_progress_ms) < 5000u &&
               (uint32_t)(Timer::GetTicks() - read_start_ms) < 20000u) {
            if (KuronoShell::IsCommandCancelRequested()) {
                recv_aborted = true;
                break;
            }
            TCPStack::Tick();
            // pump ui at ~10 fps, not per recv iteration: a per-chunk full-screen
            // repaint throttled downloads to the ui frame rate.
            if ((uint32_t)(Timer::GetTicks() - last_pump_ms) >= 100u) {
                if (!g_kpkg_bg_install) KuronoShell::PumpUI();
                last_pump_ms = Timer::GetTicks();
            }
            int got = TCPStack::Recv(sock, response + total, PKG_HTTP_BUFFER_MAX - total);
            if (got < 0) {
                pset_sync_message("TCP receive failed while reading repository data.");
                break;
            }
            if (got == 0) {
                if (TCPStack::IsPeerClosed(sock)) {
                    break;
                }
                if ((uint32_t)(Timer::GetTicks() - last_pump_ms) >= 100u) {
                    if (!g_kpkg_bg_install) KuronoShell::PumpUI();
                    last_pump_ms = Timer::GetTicks();
                }
                /* ~1ms throttle: PIT-polled wait so this loop doesn't
                   call Tick/PumpUI thousands of times per ms while waiting
                   for the next chunk. */
                uint32_t iter_start = Timer::GetTicks();
                while ((uint32_t)(Timer::GetTicks() - iter_start) < 1u) {
                    __asm__ __volatile__("pause");
                }
                continue;
            }
            total += got;
            last_progress_ms = Timer::GetTicks();
            if (!header_logged && pfind_header_end(response, total) >= 0) {
                header_logged = true;
                phttp_log_num("response headers received at byte: ", pfind_header_end(response, total));
            }
            if (total - prog_emit_anchor >= 16384) {
                prog_emit_anchor = total;
                char line[88];
                int lp = 0;
                lp = pa(line, lp, sizeof(line), "[kpkg] received ");
                lp = pai(line, lp, sizeof(line), (unsigned int)total);
                lp = pa(line, lp, sizeof(line), " bytes...\n");
                KuronoShell::EmitIncrementalRange(line, 0, lp);
            }
        }

        if (recv_aborted) {
            phttp_log("receive aborted (Ctrl+C)");
            pset_sync_message("Interrupted (Ctrl+C).");
            break;
        }
        phttp_log_num("total bytes received: ", total);

        if (total <= 0) {
            phttp_log("no HTTP payload received");
            pset_sync_message("Remote server returned no HTTP payload.");
            break;
        }

        response[total] = 0;
        int header_end = pfind_header_end(response, total);
        if (header_end < 0) {
            phttp_log("missing header terminator");
            pset_sync_message("HTTP response was missing headers terminator.");
            break;
        }

        int status = 0;
        const char* status_ptr = response;
        while (*status_ptr && *status_ptr != ' ') status_ptr++;
        if (*status_ptr == ' ') status = (int)patoi(status_ptr + 1);
        if (status_out) *status_out = status;
        phttp_log_num("HTTP status: ", status);

        bool chunked = pcontains(response, "Transfer-Encoding: chunked");
        int body_bytes = total - header_end;
        if (chunked) {
            phttp_log("body is chunked, decoding");
            body_bytes = pdecode_chunked(response + header_end, total - header_end, body_out, body_max);
            if (body_bytes < 0) {
                phttp_log("chunked decode FAILED");
                pset_sync_message("Chunked HTTP body decoding failed.");
                break;
            }
        } else {
            if (body_bytes > body_max - 1) body_bytes = body_max - 1;
            memcpy(body_out, response + header_end, body_bytes);
        }
        body_out[body_bytes] = 0;
        if (body_len_out) *body_len_out = body_bytes;
        phttp_log_num("body bytes received: ", body_bytes);
        phttp_log("--- phttp_get OK ---");
        ok = true;
    } while (false);

    if (!ok) phttp_log("--- phttp_get FAILED ---");
    KernelHeap::Free(response);
    if (sock >= 0) TCPStack::Close(sock);
    return ok;
}
// SHA-256
struct sha256_ctx { uint32_t s[8]; uint64_t bits; uint8_t buf[64]; int buf_len; };
static const uint32_t SHA_K[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};
static uint32_t rrot(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static void sha_compress(sha256_ctx* c, const uint8_t* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) | ((uint32_t)p[i*4+2] << 8) | p[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rrot(w[i-15], 7) ^ rrot(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = rrot(w[i-2], 17) ^ rrot(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=c->s[0],b=c->s[1],cc=c->s[2],d=c->s[3],e=c->s[4],f=c->s[5],g=c->s[6],h=c->s[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rrot(e,6)^rrot(e,11)^rrot(e,25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + SHA_K[i] + w[i];
        uint32_t S0 = rrot(a,2)^rrot(a,13)^rrot(a,22);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + mj;
        h=g; g=f; f=e; e=d+t1; d=cc; cc=b; b=a; a=t1+t2;
    }
    c->s[0]+=a; c->s[1]+=b; c->s[2]+=cc; c->s[3]+=d;
    c->s[4]+=e; c->s[5]+=f; c->s[6]+=g; c->s[7]+=h;
}
static void sha_init(sha256_ctx* c) {
    c->s[0]=0x6a09e667u; c->s[1]=0xbb67ae85u; c->s[2]=0x3c6ef372u; c->s[3]=0xa54ff53au;
    c->s[4]=0x510e527fu; c->s[5]=0x9b05688cu; c->s[6]=0x1f83d9abu; c->s[7]=0x5be0cd19u;
    c->bits = 0; c->buf_len = 0;
}
static void sha_update(sha256_ctx* c, const uint8_t* d, int n) {
    c->bits += (uint64_t)n * 8u;
    // whole blocks straight from the input: hashing a 330 mb binary one byte at a
    // time through the staging buffer was the slow part.
    while (n >= 64 && c->buf_len == 0) { sha_compress(c, d); d += 64; n -= 64; }
    while (n > 0) {
        int take = 64 - c->buf_len;
        if (take > n) take = n;
        for (int i = 0; i < take; i++) c->buf[c->buf_len + i] = d[i];
        c->buf_len += take; d += take; n -= take;
        if (c->buf_len == 64) { sha_compress(c, c->buf); c->buf_len = 0; }
    }
}
static void sha_final(sha256_ctx* c, uint8_t out[32]) {
    c->buf[c->buf_len++] = 0x80;
    if (c->buf_len > 56) {
        while (c->buf_len < 64) c->buf[c->buf_len++] = 0;
        sha_compress(c, c->buf); c->buf_len = 0;
    }
    while (c->buf_len < 56) c->buf[c->buf_len++] = 0;
    uint64_t bits = c->bits;
    for (int i = 7; i >= 0; i--) c->buf[c->buf_len++] = (uint8_t)(bits >> (i*8));
    sha_compress(c, c->buf);
    for (int i = 0; i < 8; i++) {
        out[i*4]   = (uint8_t)(c->s[i] >> 24);
        out[i*4+1] = (uint8_t)(c->s[i] >> 16);
        out[i*4+2] = (uint8_t)(c->s[i] >> 8);
        out[i*4+3] = (uint8_t)(c->s[i]);
    }
}
static void sha_hex(const uint8_t in[32], char out[65]) {
    static const char* hx = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i*2]   = hx[(in[i] >> 4) & 0xF];
        out[i*2+1] = hx[in[i] & 0xF];
    }
    out[64] = 0;
}
static bool sha_eq_hex(const uint8_t in[32], const char* hex) {
    char calc[65]; sha_hex(in, calc);
    int i = 0;
    while (calc[i] && hex[i]) {
        char a = calc[i], b = hex[i];
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b) return false;
        i++;
    }
    return calc[i] == 0 && hex[i] == 0;
}

// minimal JSON field readers
static const char* jskip_ws(const char* p) {
    while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}
// finds top-level (depth=1 object) key occurrence, returns pointer to value (after ':' + ws) or null
static const char* jfind_key(const char* obj_start, const char* key) {
    const char* p = jskip_ws(obj_start);
    if (*p != '{') return nullptr;
    p++;
    int depth = 1;
    bool in_str = false;
    while (*p && depth >= 1) {
        if (in_str) { if (*p == '\\' && p[1]) p++; else if (*p == '"') in_str = false; p++; continue; }
        if (*p == '"') {
            // possible key
            if (depth == 1) {
                const char* ks = p + 1;
                const char* ke = ks;
                while (*ke && *ke != '"') { if (*ke == '\\' && ke[1]) ke++; ke++; }
                int klen = (int)(ke - ks);
                int wantlen = plen(key);
                if (klen == wantlen) {
                    bool eq = true;
                    for (int i = 0; i < klen; i++) if (ks[i] != key[i]) { eq = false; break; }
                    if (eq) {
                        const char* after = ke;
                        if (*after == '"') after++;
                        after = jskip_ws(after);
                        if (*after == ':') {
                            after = jskip_ws(after + 1);
                            return after;
                        }
                    }
                }
                p = ke;
                if (*p == '"') p++;
                continue;
            }
            in_str = true; p++; continue;
        }
        if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') depth--;
        p++;
    }
    return nullptr;
}
static int jread_string(const char* p, char* out, int max) {
    p = jskip_ws(p);
    if (*p != '"') { if (max > 0) out[0] = 0; return 0; }
    p++;
    int o = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            char esc = *p++;
            if (esc == 'n') c = '\n';
            else if (esc == 't') c = '\t';
            else if (esc == 'r') c = '\r';
            else c = esc;
        }
        if (o < max - 1) out[o++] = c;
    }
    if (max > 0) out[o] = 0;
    return o;
}
static unsigned int jread_uint(const char* p) {
    p = jskip_ws(p);
    if (*p == '"') p++;
    unsigned int v = 0;
    while (*p >= '0' && *p <= '9') { v = v * 10u + (unsigned int)(*p - '0'); p++; }
    return v;
}
// scan top-level array of objects, calling cb for each element body
static int jforeach_object(const char* arr_start, void (*cb)(const char* obj_start, void* ctx), void* ctx) {
    const char* p = jskip_ws(arr_start);
    if (*p != '[') return 0;
    p++;
    int count = 0;
    while (*p) {
        if (!g_kpkg_bg_install) KuronoShell::PumpUI();
        p = jskip_ws(p);
        if (*p == ']') break;
        if (*p == ',') { p++; continue; }
        if (*p == '{') {
            const char* obj = p;
            int depth = 1;
            p++;
            bool in_str = false;
            while (*p && depth > 0) {
                if (in_str) { if (*p == '\\' && p[1]) p++; else if (*p == '"') in_str = false; }
                else {
                    if (*p == '"') in_str = true;
                    else if (*p == '{') depth++;
                    else if (*p == '}') depth--;
                }
                p++;
            }
            cb(obj, ctx);
            count++;
        } else p++;
    }
    return count;
}
// foreach string in array
static int jforeach_string(const char* arr_start, void (*cb)(const char* s, void* ctx), void* ctx) {
    const char* p = jskip_ws(arr_start);
    if (*p != '[') return 0;
    p++;
    int count = 0;
    while (*p) {
        p = jskip_ws(p);
        if (*p == ']') break;
        if (*p == ',') { p++; continue; }
        if (*p == '"') {
            char buf[64];
            int n = jread_string(p, buf, sizeof(buf));
            (void)n;
            cb(buf, ctx);
            count++;
            p++;
            while (*p && *p != '"') { if (*p == '\\' && p[1]) p++; p++; }
            if (*p == '"') p++;
        } else p++;
    }
    return count;
}

// ustar tar reader
static unsigned int oct_to_uint(const char* s, int n) {
    unsigned int v = 0;
    for (int i = 0; i < n && s[i] >= '0' && s[i] <= '7'; i++) v = v * 8u + (unsigned int)(s[i] - '0');
    return v;
}
static bool ustar_extract(const char* archive, int archive_len, const char* base_dir) {
    int pos = 0;
    bool any = false;
    while (pos + 512 <= archive_len) {
        if (!g_kpkg_bg_install) KuronoShell::PumpUI();
        Scheduler::CondResched();   // per tar entry: the firefox launch unpacks several
        const char* hdr = archive + pos;
        // empty block = end
        bool empty = true;
        for (int i = 0; i < 512; i++) if (hdr[i] != 0) { empty = false; break; }
        if (empty) break;

        char name[200];
        int nl = 0;
        while (nl < 100 && hdr[nl]) { name[nl] = hdr[nl]; nl++; }
        name[nl] = 0;
        unsigned int fsize = oct_to_uint(hdr + 124, 12);
        char typeflag = hdr[156];

        pos += 512;
        if (pos + (int)fsize > archive_len) break;

        if (typeflag == '0' || typeflag == 0 || typeflag == '7') {
            char full[256];
            int fp = 0;
            fp = pa(full, fp, sizeof(full), base_dir);
            if (fp == 0 || full[fp - 1] != '/') fp = pac(full, fp, sizeof(full), '/');
            // strip leading "./"
            const char* nstart = name;
            if (nstart[0] == '.' && nstart[1] == '/') nstart += 2;
            fp = pa(full, fp, sizeof(full), nstart);

            // ensure parent directories
            char dir[256];
            int last_slash = -1;
            for (int i = 0; full[i]; i++) if (full[i] == '/') last_slash = i;
            if (last_slash > 0) {
                for (int i = 0; i < last_slash; i++) dir[i] = full[i];
                dir[last_slash] = 0;
                KVFS::Mkdirs(dir);
            }
            KVFS::WriteFile(full, archive + pos, fsize);
            any = true;
        } else if (typeflag == '5') {
            char full[256];
            int fp = 0;
            fp = pa(full, fp, sizeof(full), base_dir);
            if (fp == 0 || full[fp - 1] != '/') fp = pac(full, fp, sizeof(full), '/');
            const char* nstart = name;
            if (nstart[0] == '.' && nstart[1] == '/') nstart += 2;
            fp = pa(full, fp, sizeof(full), nstart);
            // strip trailing slash
            if (fp > 0 && full[fp - 1] == '/') full[fp - 1] = 0;
            KVFS::Mkdirs(full);
        }
        // round up to 512
        unsigned int padded = (fsize + 511u) & ~511u;
        pos += (int)padded;
    }
    return any;
}

// public wrapper so other subsystems (e.g. the firefox launcher unpacking the
// embedded xkeyboard-config tree) can extract an in-memory ustar blob.
bool PackageManager::ExtractTar(const char* archive, int archive_len, const char* base_dir) {
    return ustar_extract(archive, archive_len, base_dir);
}

// record / installed.json
static void pwrite_package_record(const Package* pkg, const char* payload, int payload_len,
                                  const char* payload_name) {
    if (!pkg) return;

    char dir[128];
    int dp = 0;
    dp = pa(dir, dp, sizeof(dir), "/var/cache/kpkg/");
    dp = pa(dir, dp, sizeof(dir), pkg->name);
    KVFS::Mkdirs(dir);

    char payload_path[160];
    int pp = 0;
    pp = pa(payload_path, pp, sizeof(payload_path), dir);
    pp = pa(payload_path, pp, sizeof(payload_path), "/");
    pp = pa(payload_path, pp, sizeof(payload_path), payload_name ? payload_name : "payload.kpkg");
    if (payload && payload_len > 0) KVFS::WriteFile(payload_path, payload, (uint32_t)payload_len);

    char meta[400];
    int mp = 0;
    mp = pa(meta, mp, sizeof(meta), "{\n  \"name\": \"");
    mp = pa(meta, mp, sizeof(meta), pkg->name);
    mp = pa(meta, mp, sizeof(meta), "\",\n  \"version\": \"");
    mp = pa(meta, mp, sizeof(meta), pkg->version);
    mp = pa(meta, mp, sizeof(meta), "\",\n  \"description\": \"");
    mp = pa(meta, mp, sizeof(meta), pkg->description);
    mp = pa(meta, mp, sizeof(meta), "\",\n  \"sha256\": \"");
    mp = pa(meta, mp, sizeof(meta), pkg->sha256);
    mp = pa(meta, mp, sizeof(meta), "\"\n}\n");

    char meta_path[160];
    int mt = 0;
    mt = pa(meta_path, mt, sizeof(meta_path), dir);
    mt = pa(meta_path, mt, sizeof(meta_path), "/manifest.json");
    KVFS::WriteString(meta_path, meta);
}

static void pregister_installed(const Package* pkg) {
    if (!pkg) return;
    KVFS::Mkdirs("/var/lib/kpkg");
    char buf[8192];
    int existing = 0;
    if (KVFS::Exists("/var/lib/kpkg/installed.json")) {
        existing = KVFS::ReadFile("/var/lib/kpkg/installed.json", buf, (uint32_t)sizeof(buf) - 1);
        if (existing < 0) existing = 0;
    }
    buf[existing] = 0;

    char rec[256];
    int rp = 0;
    rp = pa(rec, rp, sizeof(rec), "    { \"name\": \"");
    rp = pa(rec, rp, sizeof(rec), pkg->name);
    rp = pa(rec, rp, sizeof(rec), "\", \"version\": \"");
    rp = pa(rec, rp, sizeof(rec), pkg->version);
    rp = pa(rec, rp, sizeof(rec), "\", \"sha256\": \"");
    rp = pa(rec, rp, sizeof(rec), pkg->sha256);
    rp = pa(rec, rp, sizeof(rec), "\" }");

    char out[8400];
    int op = 0;
    if (existing > 4 && pcontains(buf, "\"installed\"")) {
        // splice before closing ']'
        int last_bracket = -1;
        for (int i = 0; i < existing; i++) if (buf[i] == ']') last_bracket = i;
        if (last_bracket > 0) {
            // find last non-space before ']'
            int prev = last_bracket - 1;
            while (prev > 0 && (buf[prev] == ' ' || buf[prev] == '\t' || buf[prev] == '\r' || buf[prev] == '\n')) prev--;
            for (int i = 0; i <= prev; i++) op = pac(out, op, sizeof(out), buf[i]);
            if (buf[prev] != '[') op = pac(out, op, sizeof(out), ',');
            op = pac(out, op, sizeof(out), '\n');
            op = pa(out, op, sizeof(out), rec);
            op = pa(out, op, sizeof(out), "\n  ]\n}\n");
        }
    }
    if (op == 0) {
        op = pa(out, op, sizeof(out), "{\n  \"installed\": [\n");
        op = pa(out, op, sizeof(out), rec);
        op = pa(out, op, sizeof(out), "\n  ]\n}\n");
    }
    KVFS::WriteString("/var/lib/kpkg/installed.json", out);
}

// per-package install (manifest -> tar -> extract)

static bool pfetch_manifest(Package* pkg) {
    if (!pkg || !pkg->manifest_url[0]) {
        pset_sync_message("Package has no manifest URL.");
        return false;
    }
    char* mbuf = (char*)KernelHeap::Alloc(8192);
    if (!mbuf) {
        pset_sync_message("Not enough heap for manifest buffer.");
        return false;
    }
    int status = 0, body_len = 0;
    bool ok = phttp_get(PKG_REPOSITORY_HOST, pkg->manifest_url, mbuf, 8192, &status, &body_len);
    if (!ok) { KernelHeap::Free(mbuf); return false; }
    if (status != 200) {
        pset_sync_message_http("Manifest fetch returned", status, pkg->manifest_url);
        KernelHeap::Free(mbuf);
        return false;
    }
    mbuf[body_len < 8191 ? body_len : 8191] = 0;

    char tmp[160];
    int n = jread_string(jfind_key(mbuf, "version"), tmp, sizeof(tmp));
    if (n > 0) {
        pcpy(pkg->version, tmp, sizeof(pkg->version));
        pcpy(pkg->latest_version, tmp, sizeof(pkg->latest_version));
    }
    n = jread_string(jfind_key(mbuf, "description"), tmp, sizeof(tmp));
    if (n > 0) pcpy(pkg->description, tmp, sizeof(pkg->description));
    n = jread_string(jfind_key(mbuf, "url"), tmp, sizeof(tmp));
    if (n > 0) pcpy(pkg->download_url, tmp, sizeof(pkg->download_url));
    n = jread_string(jfind_key(mbuf, "sha256"), tmp, sizeof(tmp));
    if (n > 0) pcpy(pkg->sha256, tmp, sizeof(pkg->sha256));
    unsigned int sz = jread_uint(jfind_key(mbuf, "size"));
    if (sz > 0) pkg->size = sz / 1024u + 1u;

    // dependencies array of "name-version" strings
    pkg->dep_count = 0;
    const char* deps_arr = jfind_key(mbuf, "dependencies");
    if (deps_arr) {
        struct DepCtx { Package* pkg; } dc{ pkg };
        jforeach_string(deps_arr, [](const char* s, void* ctx){
            DepCtx* d = (DepCtx*)ctx;
            if (d->pkg->dep_count >= PKG_MAX_DEPS) return;
            // strip "-version" suffix
            char name[PKG_MAX_NAME];
            int i = 0;
            while (s[i] && s[i] != '-' && i < PKG_MAX_NAME - 1) { name[i] = s[i]; i++; }
            // detect "-<digit>..." version separator
            int j = i;
            if (s[j] == '-' && s[j+1] >= '0' && s[j+1] <= '9') name[i] = 0;
            else { while (s[i] && i < PKG_MAX_NAME - 1) { name[i] = s[i]; i++; } name[i] = 0; }
            pcpy(d->pkg->deps[d->pkg->dep_count++], name, PKG_MAX_NAME);
        }, &dc);
    }

    KernelHeap::Free(mbuf);
    return true;
}

// extract host + path from "https://host/path" or "/path"
static void purl_path(const char* url, char* path_out, int max) {
    if (!url || !url[0]) { path_out[0] = 0; return; }
    if (url[0] == '/') { pcpy(path_out, url, max); return; }
    const char* p = url;
    if (p[0]=='h' && p[1]=='t' && p[2]=='t' && (p[3]=='p' || p[3]=='s')) {
        while (*p && *p != ':') p++;
        if (*p == ':') p++;
        while (*p == '/') p++;
        while (*p && *p != '/') p++;
    }
    if (*p == '/') pcpy(path_out, p, max);
    else { path_out[0] = '/'; pcpy(path_out + 1, p, max - 1); }
}

static bool pfetch_package_payload(Package* pkg) {
    if (!pkg) {
        pset_sync_message("Package payload fetch received a null package.");
        return false;
    }
    if (!pfetch_manifest(pkg)) return false;

    char path[200];
    purl_path(pkg->download_url, path, sizeof(path));
    if (!path[0]) {
        pset_sync_message("Manifest did not include a download URL.");
        return false;
    }

    char* payload = (char*)KernelHeap::Alloc(PKG_HTTP_BUFFER_MAX + 1);
    if (!payload) {
        pset_sync_message("Not enough heap for package payload buffer.");
        return false;
    }

    int status = 0, payload_len = 0;
    bool ok = phttp_get(PKG_REPOSITORY_HOST, path, payload, PKG_HTTP_BUFFER_MAX + 1, &status, &payload_len);
    if (!ok) { KernelHeap::Free(payload); return false; }
    if (status != 200) {
        pset_sync_message_http("Package download returned", status, path);
        KernelHeap::Free(payload);
        return false;
    }

    // sha256 verify
    if (pkg->sha256[0]) {
        sha256_ctx ctx; sha_init(&ctx);
        sha_update(&ctx, (const uint8_t*)payload, payload_len);
        uint8_t digest[32]; sha_final(&ctx, digest);
        if (!sha_eq_hex(digest, pkg->sha256)) {
            char msg[200]; int p = 0;
            p = pa(msg, p, sizeof(msg), "SHA256 mismatch for ");
            p = pa(msg, p, sizeof(msg), pkg->name);
            p = pa(msg, p, sizeof(msg), " (expected ");
            for (int i = 0; i < 8 && pkg->sha256[i]; i++) p = pac(msg, p, sizeof(msg), pkg->sha256[i]);
            p = pa(msg, p, sizeof(msg), "...). Not installed.");
            pset_sync_message(msg);
            KernelHeap::Free(payload);   // freed after the unpack in every case
            return false;
        }
    }

    // cache + record
    pwrite_package_record(pkg, payload, payload_len, "payload.kpkg");

    // extract tar payload into /
    char dest[64];
    pcpy(dest, "/", sizeof(dest));
    bool extracted = ustar_extract(payload, payload_len, dest);
    (void)extracted;

    KernelHeap::Free(payload);
    pregister_installed(pkg);
    return true;
}

// the firefox installer streams the tar over http into a state machine that writes
// each entry straight into kvfs, because the archive is far too big to buffer. the
// tar's firefox prefix is remapped to /apps/firefox, and only one entry is in flight.

// origin host that actually serves /packages/firefox/* (see ip fallbacks).
static const char* FF_ORIGIN_HOST = "kurono.satorut.com";
// the full firefox package includes the binaries, library closure and gecko resources.
// one library is swapped for a no-op stub because its tls segment broke musl at dlopen.
static const char* FF_TAR_PATH    = "/packages/firefox/firefox-140.11.0esr-full2.tar";
// the first launch download has no signed index to lean on, so it is pinned: size and sha-256 of exactly this
// tar (the same hashes the signed index lists for the firefox package). a different tar needs a new kernel or
// the signed route. kurono.ffmirror (a test mirror) skips the pin.
static const char* FF_TAR_SHA256  = "2cb67f7c17c37676a5b485c74e3dc1f367c8e00b32a5662f565ab85ed7fabec4";
static const int   FF_TAR_SIZE    = 274565120;
// the only FFNEXT.TAR that is used: the 153 esr package rebuilt from the official apks
// (tools/media-av/mkffnext.sh). a file of another size or hash is refused before unpacking.
static const char* FFNEXT_TAR_SHA256 = "ebab44c0a5b80847d667be02bdf1f22dbd52f855bdf4a2eff306f29746c75105";
static const uint64_t FFNEXT_TAR_SIZE = 379197440ull;
// the package origin ip; a dev-only slirp mirror (10.0.2.100) can be used locally while
// iterating, but commits keep this ip.
static const uint32_t FF_ORIGIN_IP =
    // the real firefox package origin. a dev-only slirp/tap mirror may be swapped
    // in here UNCOMMITTED while iterating; every commit ships this real ip.
    (((uint32_t)38 << 24) | ((uint32_t)49 << 16) |
     ((uint32_t)215 << 8) | (uint32_t)151);

// remap a tar entry name ("firefox/lib/libxul.so", "firefox/firefox", or a
// bare "firefox/") to an absolute kvfs path under /apps/firefox. returns false
// for the bare top-level dir entry (nothing to create beyond /apps/firefox).
static bool ff_map_entry(const char* name, char* out, int out_max) {
    const char* n = name;
    if (n[0] == '.' && n[1] == '/') n += 2;
    // strip the single leading "firefox/" closure prefix.
    const char* pfx = "firefox/";
    int i = 0;
    while (pfx[i] && n[i] == pfx[i]) i++;
    if (pfx[i] == 0) n += i; else return false; // not under firefox/ -> skip
    if (n[0] == 0) return false;                 // the "firefox/" dir itself
    int p = 0;
    p = pa(out, p, out_max, "/apps/firefox/");
    p = pa(out, p, out_max, n);
    // trim a trailing slash for directory entries.
    if (p > 0 && out[p - 1] == '/') out[--p] = 0;
    return p > 0;
}

// running count only: the package size changes between firefox builds and the
// stream does not carry a total, so a fixed "of N MB" went past 100%.
static void ff_progress(int bytes_done) {
    char line[96];
    int lp = 0;
    lp = pa(line, lp, sizeof(line), "[kpkg] firefox: ");
    lp = pai(line, lp, sizeof(line), (unsigned int)(bytes_done / (1024 * 1024)));
    lp = pa(line, lp, sizeof(line), " MB extracted...\n");
    KuronoShell::EmitIncrementalRange(line, 0, lp);
}

// ustar streaming state. we never hold more than one entry's body at once.
struct FfTarState {
    // header accumulation (always exactly 512 bytes once we have one).
    uint8_t  hdr[512] = {};
    int      hdr_fill = 0;
    bool     in_body = false;  // currently consuming an entry body
    uint8_t* body = nullptr;   // staging buffer for the current entry (or null)
    unsigned int body_size = 0;    // entry data size
    unsigned int body_got = 0;     // bytes of body received so far
    unsigned int body_pad = 0;  // padding bytes remaining after body
    PathBuf  cur_path;
    bool     cur_skip = false;  // entry not under firefox/ -> drop
    int      files = 0;         // file entries extracted
    int      bytes_extracted = 0;  // running content total for progress
    bool     error = false;
};

// consume `len` bytes from the stream into the ustar state machine.
static void ff_tar_feed(FfTarState* st, const uint8_t* data, int len) {
    if (!st->cur_path.ok()) { st->error = true; return; }
    int off = 0;
    while (off < len && !st->error) {
        if (!st->in_body) {
            // accumulate a 512-byte header block.
            int need = 512 - st->hdr_fill;
            int take = (len - off < need) ? (len - off) : need;
            for (int i = 0; i < take; i++) st->hdr[st->hdr_fill + i] = data[off + i];
            st->hdr_fill += take;
            off += take;
            if (st->hdr_fill < 512) return;
            st->hdr_fill = 0;

            // empty block = end of archive.
            bool empty = true;
            for (int i = 0; i < 512; i++) if (st->hdr[i] != 0) { empty = false; break; }
            if (empty) return;

            char name[200];
            int nl = 0;
            while (nl < 100 && st->hdr[nl]) { name[nl] = (char)st->hdr[nl]; nl++; }
            name[nl] = 0;
            unsigned int fsize = oct_to_uint((const char*)st->hdr + 124, 12);
            char typeflag = (char)st->hdr[156];

            st->body_size = fsize;
            st->body_got = 0;
            st->body_pad = (512u - (fsize & 511u)) & 511u;
            st->cur_skip = !ff_map_entry(name, st->cur_path, KVFS_MAX_PATH);

            if (typeflag == '5') {
                // directory entry.
                if (!st->cur_skip) KVFS::Mkdirs(st->cur_path);
                st->cur_skip = true;          // no body for dirs
            } else if (typeflag == '0' || typeflag == 0 || typeflag == '7') {
                if (!st->cur_skip && fsize > 0) {
                    // ensure parent dir, then stage the body.
                    PathBuf parent;
                    if (!parent.ok()) { st->error = true; return; }
                    pdirname(st->cur_path, parent, KVFS_MAX_PATH);
                    KVFS::Mkdirs(parent);
                    st->body = (uint8_t*)KernelHeap::Alloc(fsize);
                    if (!st->body) {
                        pset_sync_message("Not enough heap to stage a firefox entry.");
                        st->error = true;
                        return;
                    }
                } else if (!st->cur_skip && fsize == 0) {
                    // zero-length regular file (touch it).
                    PathBuf parent;
                    if (!parent.ok()) { st->error = true; return; }
                    pdirname(st->cur_path, parent, KVFS_MAX_PATH);
                    KVFS::Mkdirs(parent);
                    KVFS::WriteFile(st->cur_path, "", 0);
                    st->files++;
                }
            } else {
                st->cur_skip = true;          // symlink/other types: skip body
            }
            st->in_body = (st->body_size > 0 || st->body_pad > 0);
            continue;
        }

        // in body: first consume up to body_size, then body_pad.
        if (st->body_got < st->body_size) {
            unsigned int remain = st->body_size - st->body_got;
            int take = (len - off < (int)remain) ? (len - off) : (int)remain;
            if (st->body && !st->cur_skip) {
                for (int i = 0; i < take; i++) st->body[st->body_got + i] = data[off + i];
            }
            st->body_got += (unsigned int)take;
            off += take;
            st->bytes_extracted += take;
            if (st->body_got == st->body_size) {
                if (st->body && !st->cur_skip) {
                    if (KVFS::WriteFile(st->cur_path, st->body, st->body_size) < 0) {
                        pset_sync_message("Failed to write a firefox entry to kvfs.");
                        st->error = true;
                    } else {
                        st->files++;
                        ff_progress(st->bytes_extracted);
                    }
                    KernelHeap::Free(st->body);
                    st->body = nullptr;
                }
            }
        } else if (st->body_pad > 0) {
            unsigned int remain = st->body_pad;
            int take = (len - off < (int)remain) ? (len - off) : (int)remain;
            st->body_pad -= (unsigned int)take;
            off += take;
        }
        if (st->body_got >= st->body_size && st->body_pad == 0) {
            st->in_body = false;
            st->cur_skip = false;
        }
    }
}

// kurono.ffmirror=a.b.c.d on the cmdline swaps the download origin ip (test
// mirrors); 0 keeps the real origin. kurono.ffnolocal=1 skips the partition
// file below.
uint32_t g_ff_origin_override = 0;
bool g_ff_pin_force = false;       // kurono.ffpin=1: check the pinned hash even against a test mirror
bool g_ff_nolocal = false;

// install firefox from the root file FIREFOX.TAR on the KURONO partition. it reads the
// whole tar into one buffer, returns 0 when the file is absent and -1 when the
// install failed, and saves the source size so a different package replaces the install.
static const char* const FF_PKG_STAMP = "/home/user/.kurono/ffpkg.stamp";
// the newer firefox package is FFNEXT.TAR on the KURONO partition (153 esr), the default
// when present and whole; discord's calls need 142 or newer. back to 140: FIREFOX.TAR,
// `firefox use 140`, firefox.next=0 or kurono.firefox=esr; it also gets its own profile.
int g_ff_channel = -1;   // boot flag: -1 ui.conf decides, 0 esr, 1 next
// the refusal marker: after a failed profile copy (no room), start is refused until
// `firefox use 153` asks again, so the package is not unpacked every start.
static const char* const FF_NEXT_REFUSED = "/home/user/.kurono/ffnext.nospace";
bool FfNextRefused() { return KVFS::Exists(FF_NEXT_REFUSED); }
void FfNextRefuse() { KVFS::Mkdirs("/home/user/.kurono"); KVFS::WriteString(FF_NEXT_REFUSED, "no room for the firefox 153 profile copy\n"); }
void FfNextRefusalClear() { KVFS::Unlink(FF_NEXT_REFUSED); }
bool FfNextWanted() {
    if (g_ff_channel == 0) return false;
    if (g_ff_channel < 0 && UIConfig::Int("firefox.next", 1) == 0) return false;
    return !FfNextRefused();
}
static int ff_tar_check(const char* name83, uint64_t sz);   // 1 whole, 0 cut/not this package, -1 read error
static const char* ff_tar83() {
    static const char kEsr[11]  = { 'F','I','R','E','F','O','X',' ','T','A','R' };
    static const char kNext[11] = { 'F','F','N','E','X','T',' ',' ','T','A','R' };
    if (!FfNextWanted()) return kEsr;
    uint64_t sz = 0;
    if (DiskLog::StatRootFile(kNext, &sz) != 0 || !sz) {
        if (g_ff_channel == 1)
            SerialLogger::Log("[fftl] the next firefox is asked for but FFNEXT.TAR is not on the KURONO partition\r\n");
        return kEsr;
    }
    static uint64_t s_whole = 0;   // the size that was checked and is complete
    if (s_whole != sz) {
        int r = ff_tar_check(kNext, sz);
        if (r == 0) return kEsr;
        if (r < 0) return kNext;   // a read error keeps what is installed
        s_whole = sz;
    }
    return kNext;
}
// the next package is chosen and complete: safe to check room before it is unpacked.
bool FfNextUsable() { return ff_tar83()[2] == 'N'; }
// the major version of the installed package, 0 when there is none
int FfInstalledMajor() {
    char b[2048];
    int n = KVFS::ReadFile("/apps/firefox/application.ini", b, sizeof(b) - 1);
    if (n <= 0) return 0;
    b[n] = 0;
    for (const char* p = b; *p; p++) {
        if (p != b && p[-1] != '\n') continue;
        const char* k = "Version=";
        const char* q = p;
        while (*k && *q == *k) { q++; k++; }
        if (*k) continue;
        int v = 0;
        while (*q >= '0' && *q <= '9') v = v * 10 + (*q++ - '0');
        return v;
    }
    return 0;
}
static void ff_pkg_stamp_write(uint64_t sz) {
    char b[24]; int n = 0; char t[24]; int k = 0;
    do { t[k++] = (char)('0' + (int)(sz % 10)); sz /= 10; } while (sz && k < 20);
    while (k) b[n++] = t[--k];
    b[n++] = '\n';
    KVFS::Mkdirs("/home/user/.kurono");
    KVFS::WriteFile(FF_PKG_STAMP, b, (uint32_t)n);
}
// FIREFOX.TAR is copied by hand, so walk its headers first: every entry inside the file,
// libxul there, then the end block. kurono.fftarcheck=0 skips the walk.
bool g_ff_tarcheck = true;
// 1 the file matches, 0 it does not, -1 it could not be read.
static int ff_root_sha256(const char* name83, uint64_t sz, uint8_t out[32]) {
    if (!sz) return 1;
    const uint32_t CH = 4u << 20;
    uint8_t* buf = (uint8_t*)KernelHeap::Alloc(CH);
    if (!buf) return -1;
    sha256_ctx c; sha_init(&c);
    int r = 1;
    for (uint64_t off = 0; off < sz; ) {
        uint32_t n = (sz - off) > CH ? CH : (uint32_t)(sz - off);
        int64_t got = DiskLog::ReadRootFileAt(name83, off, buf, n);
        if (got != (int64_t)n) { r = -1; break; }
        sha_update(&c, buf, (int)n);
        off += n;
    }
    KernelHeap::Free(buf);
    if (r == 1) sha_final(&c, out);
    return r;
}
static int ff_next_pin(const char* name83, uint64_t sz) {
    if (sz != FFNEXT_TAR_SIZE) return 0;
    uint8_t dg[32];
    int r = ff_root_sha256(name83, sz, dg);
    if (r != 1) return r;
    return sha_eq_hex(dg, FFNEXT_TAR_SHA256) ? 1 : 0;
}
static int ff_tar_check(const char* name83, uint64_t sz) {
    if (name83[2] == 'N') {   // FFNEXT.TAR: only the rebuilt package, checked by size and sha256
        static uint64_t s_pin_ok = 0;
        if (s_pin_ok != sz) {
            int pr = ff_next_pin(name83, sz);
            if (pr < 0) {
                SerialLogger::Log("[fftl] FFNEXT.TAR could not be read: keeping the installed package\r\n");
                return -1;
            }
            if (pr == 0) {
                SerialLogger::Log("[fftl] FFNEXT.TAR does not match its pinned checksum: not used\r\n");
                return 0;
            }
            s_pin_ok = sz;
        }
        return 1;
    }
    if (!g_ff_tarcheck) return 1;
    uint8_t h[512];
    bool xul = false;
    for (uint64_t off = 0; off + 512 <= sz; ) {
        int64_t got = DiskLog::ReadRootFileAt(name83, off, h, 512);
        if (got != 512) {
            if (got < 0 || got > 0) {
                SerialLogger::Log(name83[2] == 'N' ? "[fftl] FFNEXT.TAR" : "[fftl] FIREFOX.TAR");
                SerialLogger::Log(" could not be read: keeping the installed package\r\n");
                return -1;
            }
            break;
        }
        bool zero = true;
        for (int i = 0; i < 512 && zero; i++) zero = h[i] == 0;
        if (zero) { if (xul) return 1; break; }
        char name[101];
        for (int i = 0; i < 100; i++) name[i] = (char)h[i];
        name[100] = 0;
        if (peq((name[0] == '.' && name[1] == '/') ? name + 2 : name, "firefox/libxul.so")) xul = true;
        uint64_t n = oct_to_uint((const char*)h + 124, 12);
        off += 512 + ((n + 511) & ~511ull);
    }
    SerialLogger::Log(name83[2] == 'N' ? "[fftl] FFNEXT.TAR" : "[fftl] FIREFOX.TAR");
    SerialLogger::Log(" is cut short or not a firefox package: not used\r\n");
    return 0;
}
// true when FIREFOX.TAR is on the partition and is not the package the saved
// install came from (no stamp yet counts as different). no local package: false.
bool FfPkgStampDiffers() {
    const char* T83 = ff_tar83();
    uint64_t sz = 0;
    if (DiskLog::StatRootFile(T83, &sz) != 0 || sz == 0) return false;
    char b[32]; int n = KVFS::ReadFile(FF_PKG_STAMP, b, sizeof(b) - 1);
    if (n <= 0) return ff_tar_check(T83, sz) == 1;
    uint64_t v = 0;
    for (int i = 0; i < n && b[i] >= '0' && b[i] <= '9'; i++) v = v * 10 + (uint64_t)(b[i] - '0');
    return v != sz && ff_tar_check(T83, sz) == 1;
}

static int ff_local_install() {
    const char* F83 = ff_tar83();
    uint64_t sz = 0;
    int rc = DiskLog::StatRootFile(F83, &sz);
    // an empty FIREFOX.TAR counts as absent (StatRootFile now reports empty
    // files as present), so the network fallback still runs.
    if (rc != 0 || sz == 0) {
        phttp_log_num("firefox: no FIREFOX.TAR on KURONO partition, rc ", rc);
        return 0;
    }
    if (sz < (1ull << 20) || sz > 0xF0000000ull) {
        pset_sync_message("FIREFOX.TAR on the KURONO partition has an implausible size.");
        return -1;
    }
    phttp_log_num("firefox: FIREFOX.TAR found, MB ", (int)(sz >> 20));
    {
        int tr = ff_tar_check(F83, sz);
        if (tr < 0) {
            pset_sync_message("FIREFOX.TAR on the KURONO partition could not be read.");
            return -1;
        }
        if (tr == 0) {
            pset_sync_message("FIREFOX.TAR on the KURONO partition is incomplete: copy it again.");
            return -1;
        }
    }
    uint64_t alloc = (sz + 4095) & ~4095ull;
    uint8_t* buf = (uint8_t*)PMM::AllocBytes((size_t)alloc); TaskMem::ChargeFrames(buf, (size_t)alloc);
    if (!buf) { pset_sync_message("Not enough free memory to load FIREFOX.TAR."); return -1; }
    uint32_t t0 = Timer::GetTicks();
    phttp_log("firefox: [fftl] FIREFOX.TAR read start");
    rc = DiskLog::ReadRootFile(F83, buf, alloc, nullptr);
    if (rc != 0) {
        TaskMem::UnchargeFrames(buf); PMM::FreeBytes(buf, (size_t)alloc);
        pset_sync_message(DiskLog::RootFileMsg(rc));
        return -1;
    }
    phttp_log_num("firefox: [fftl] FIREFOX.TAR read end, ms ", (int)(Timer::GetTicks() - t0));
    phttp_log("firefox: [fftl] extract start");
    if (KVFS::Exists("/apps/firefox")) VfsWalk::RmTree("/apps/firefox");
    KVFS::Mkdirs("/apps/firefox");
    FfTarState st;
    if (!st.cur_path.ok()) { pset_sync_message("Not enough memory."); return -1; }
    uint64_t off = 0;
    while (off < sz && !st.error) {
        uint64_t n = sz - off;
        if (n > (1u << 20)) n = (1u << 20);
        ff_tar_feed(&st, buf + off, (int)n);
        off += n;
        if (KuronoShell::IsCommandCancelRequested()) { st.error = true; break; }
    }
    if (st.body) KernelHeap::Free(st.body);
    TaskMem::UnchargeFrames(buf); PMM::FreeBytes(buf, (size_t)alloc);
    if (st.error || !KVFS::Exists("/apps/firefox/firefox")) {
        pset_sync_message("FIREFOX.TAR did not contain a usable firefox/firefox.");
        return -1;
    }
    phttp_log("firefox: [fftl] extract end");
    phttp_log_num("firefox: FIREFOX.TAR entries extracted ", st.files);
    phttp_log_num("firefox: FIREFOX.TAR install ms ", (int)(Timer::GetTicks() - t0));
    ff_pkg_stamp_write(sz);
    return 1;
}

static bool ff_stream_install() {
    if (!g_ff_nolocal) {
        int lr = ff_local_install();
        if (lr == 1) return true;
        if (lr < 0) return false;
    }
    if (!TCPStack::IsUp()) {
        pset_sync_message("No FIREFOX.TAR on the KURONO partition and no network: copy FIREFOX.TAR to the KURONO partition root.");
        return false;
    }

    int sock = TCPStack::Socket(SOCK_STREAM);
    if (sock < 0) { pset_sync_message("No free TCP socket for firefox download."); return false; }

    phttp_log("firefox: connecting to origin");
    if (!TCPStack::Connect(sock, g_ff_origin_override ? g_ff_origin_override : FF_ORIGIN_IP, 80)) {
        TCPStack::Close(sock);
        pset_sync_message("No FIREFOX.TAR on the KURONO partition and the download failed: copy FIREFOX.TAR to the KURONO partition root.");
        return false;
    }

    char request[256];
    int rp = 0;
    rp = pa(request, rp, sizeof(request), "GET ");
    rp = pa(request, rp, sizeof(request), FF_TAR_PATH);
    rp = pa(request, rp, sizeof(request), " HTTP/1.1\r\nHost: ");
    rp = pa(request, rp, sizeof(request), FF_ORIGIN_HOST);
    rp = pa(request, rp, sizeof(request), "\r\nUser-Agent: Kurono-kpkg/1.0\r\nConnection: close\r\nAccept: */*\r\n\r\n");
    if (TCPStack::Send(sock, request, rp) != rp) {
        TCPStack::Close(sock);
        pset_sync_message("TCP send failed requesting the firefox tar.");
        return false;
    }

    // wipe any partial prior install so a retry is clean.
    if (KVFS::Exists("/apps/firefox")) VfsWalk::RmTree("/apps/firefox");
    KVFS::Mkdirs("/apps/firefox");

    const int RBUF = 64 * 1024;
    uint8_t* rbuf = (uint8_t*)KernelHeap::Alloc(RBUF);
    if (!rbuf) { TCPStack::Close(sock); pset_sync_message("No heap for firefox recv buffer."); return false; }

    FfTarState st;
    if (!st.cur_path.ok()) { TCPStack::Close(sock); pset_sync_message("Not enough memory."); return false; }
    sha256_ctx ffh;                 // over the whole body, checked against the pin at the end
    sha_init(&ffh);

    // header skip + chunked support, both done incrementally.
    bool headers_done = false;
    bool chunked = false;
    int  header_match = 0;          // tracks "\r\n\r\n"
    char header_scan[512];
    int  header_scan_len = 0;
    // chunked-decode state (only used if Transfer-Encoding: chunked).
    int  chunk_remaining = 0;       // bytes left in the current chunk body
    int  chunk_state = 0;           // 0=size line, 1=body, 2=crlf after body
    int  http_status = 0;

    bool ok = false;
    uint32_t last_progress_ms = Timer::GetTicks();
    uint32_t last_pump_ms = Timer::GetTicks();
    int total_body = 0;
    int last_logged_mb = -1;

    while (true) {
        if (KuronoShell::IsCommandCancelRequested()) {
            pset_sync_message("firefox install interrupted (Ctrl+C).");
            break;
        }
        TCPStack::Tick();
        // pump the ui at most ~10 fps, NOT every recv iteration: a full-screen
        // software repaint per 64 kb chunk throttled the download to the desktop
        // frame rate (~0.5 mb/s regardless of link speed). gating it lets recv
        // run at network/extract speed while the progress ui still updates.
        if ((uint32_t)(Timer::GetTicks() - last_pump_ms) >= 100u) {
            if (!g_kpkg_bg_install) KuronoShell::PumpUI();
            last_pump_ms = Timer::GetTicks();
        }
        // byte-progress to serial so a headless run shows download liveness.
        //
        int cur_mb = total_body / (1024 * 1024);
        if (cur_mb != last_logged_mb) {
            last_logged_mb = cur_mb;
            phttp_log_num("firefox: body MB ", cur_mb);
        }
        int got = TCPStack::Recv(sock, rbuf, RBUF);
        if (got < 0) { pset_sync_message("TCP receive failed during firefox download."); break; }
        if (got == 0) {
            if (TCPStack::IsPeerClosed(sock)) {
                // peer closed: treat as end-of-stream. ok iff we got the exe.
                ok = !st.error && KVFS::Exists("/apps/firefox/firefox");
                break;
            }
            // 60s idle cap - the tar is big but SLIRP keeps feeding while alive.
            if ((uint32_t)(Timer::GetTicks() - last_progress_ms) > 60000u) {
                pset_sync_message("firefox download stalled (no data for 60s).");
                break;
            }
            uint32_t iter = Timer::GetTicks();
            while ((uint32_t)(Timer::GetTicks() - iter) < 1u) __asm__ __volatile__("pause");
            continue;
        }
        last_progress_ms = Timer::GetTicks();

        int off = 0;
        if (!headers_done) {
            // scan byte-by-byte for end of headers; capture the status line +
            // Transfer-Encoding from the first chunk(s).
            for (; off < got && !headers_done; off++) {
                char c = (char)rbuf[off];
                if (header_scan_len < (int)sizeof(header_scan) - 1)
                    header_scan[header_scan_len++] = c;
                if (c == '\n' && (header_match == 1 || header_match == 3)) {
                    header_match++;
                } else if (c == '\r') {
                    header_match = (header_match == 0 || header_match == 2) ? header_match + 1 : 1;
                } else {
                    header_match = 0;
                }
                if (header_match == 4) { headers_done = true; off++; break; }
            }
            if (headers_done) {
                header_scan[header_scan_len] = 0;
                const char* sp = header_scan;
                while (*sp && *sp != ' ') sp++;
                if (*sp == ' ') http_status = (int)patoi(sp + 1);
                chunked = pcontains(header_scan, "Transfer-Encoding: chunked");
                phttp_log_num("firefox: http status ", http_status);
                if (http_status != 200) {
                    pset_sync_message_http("firefox tar fetch returned", http_status, FF_TAR_PATH);
                    break;
                }
            }
            if (!headers_done) continue;   // need more bytes for headers
        }

        // feed the remaining bytes of this chunk into the tar state machine,
        // dechunking on the way if needed.
        if (!chunked) {
            total_body += (got - off);
            sha_update(&ffh, rbuf + off, got - off);
            ff_tar_feed(&st, rbuf + off, got - off);
            if (st.error) break;
        } else {
            while (off < got && !st.error) {
                if (chunk_state == 0) {
                    // parse one hex size char at a time until CRLF.
                    char c = (char)rbuf[off++];
                    if (c == '\r') continue;
                    if (c == '\n') {
                        chunk_state = (chunk_remaining == 0) ? 3 : 1;
                        if (chunk_state == 3) { ok = !st.error && KVFS::Exists("/apps/firefox/firefox"); }
                        continue;
                    }
                    int hv = phex(c);
                    if (hv >= 0) chunk_remaining = (chunk_remaining << 4) | hv;
                } else if (chunk_state == 1) {
                    int avail = got - off;
                    int take = (avail < chunk_remaining) ? avail : chunk_remaining;
                    total_body += take;
                    sha_update(&ffh, rbuf + off, take);
                    ff_tar_feed(&st, rbuf + off, take);
                    off += take;
                    chunk_remaining -= take;
                    if (chunk_remaining == 0) chunk_state = 2;
                } else if (chunk_state == 2) {
                    char c = (char)rbuf[off++];
                    if (c == '\n') chunk_state = 0;
                } else { // chunk_state == 3: trailing/terminator, drain
                    off = got;
                }
            }
            if (st.error) break;
            if (chunk_state == 3) break;
        }
    }

    KernelHeap::Free(rbuf);
    phttp_log_num("firefox: stream ended, body bytes ", total_body);
    phttp_log_num("firefox: stream ended, tar error ", st.error ? 1 : 0);
    if (st.body) KernelHeap::Free(st.body);
    TCPStack::Close(sock);

    if (st.error) return false;
    if (!ok && !KVFS::Exists("/apps/firefox/firefox")) {
        if (!pkg_last_sync_message[0] || peq(pkg_last_sync_message, "Repository not synced yet."))
            pset_sync_message("firefox download ended without the main binary.");
        return false;
    }

    if (!g_ff_origin_override || g_ff_pin_force) {
        uint8_t dg[32];
        sha_final(&ffh, dg);
        if (total_body != FF_TAR_SIZE || !sha_eq_hex(dg, FF_TAR_SHA256)) {
            phttp_log("firefox: pinned checksum MISMATCH, removing /apps/firefox");
            VfsWalk::RmTree("/apps/firefox");
            pset_sync_message("The Firefox download does not match its pinned checksum; it was removed. Use a verified source (kpkg sync, then kpkg install firefox).");
            return false;
        }
    }
    phttp_log("firefox: pinned checksum ok (or test mirror)");
    phttp_log_num("firefox: entries extracted ", st.files);
    return true;
}

// post-extract wiring so ld-kurono + the launcher can find everything.
static void ff_finalize_install() {
    // the exe's PT_INTERP is the absolute "/lib/ld-musl-x86_64.so.1"; the loader
    // (== musl libc) ships inside the closure, so point that path + the search
    // fallbacks at it. KVFS::Resolve follows intermediate symlinks.
    KVFS::Mkdirs("/lib");
    KVFS::Symlink("/lib/ld-musl-x86_64.so.1", "/apps/firefox/lib/ld-musl-x86_64.so.1");
    KVFS::Symlink("/system/lib/ld-musl-x86_64.so.1", "/apps/firefox/lib/ld-musl-x86_64.so.1");
    KVFS::Symlink("/system/lib/libc.musl-x86_64.so.1", "/apps/firefox/lib/ld-musl-x86_64.so.1");

    // mark the binaries executable.
    KVFS::Chmod("/apps/firefox/firefox", 0755);
    KVFS::Chmod("/apps/firefox/firefox-bin", 0755);

    // gecko refuses to run with uid 0 when a user directory belongs to another uid. the
    // browser runs as the system uid, so make the directories it checks owned by that uid too.
    KVFS::Chown("/home/user", 0, 0);
    KVFS::Chown("/home/user/.config", 0, 0);
    KVFS::Chown("/home/user/.cache", 0, 0);
    KVFS::Chown("/home/user/.local", 0, 0);
    KVFS::Chown("/home/user/.local/share", 0, 0);
    KVFS::Chown("/home/user/.mozilla", 0, 0);
    KVFS::Chown("/system/run/user/1000", 0, 0);
    KVFS::Chown("/tmp", 0, 0);

    // the launcher's IsInstalled() gate wants a readable deps manifest at
    // /system/lib/firefox-deps.manifest. the package ships its own list at
    // /apps/firefox/firefox-deps.manifest - copy it across (small text).
    if (KVFS::Exists("/apps/firefox/firefox-deps.manifest")) {
        int sz = KVFS::GetFileSize("/apps/firefox/firefox-deps.manifest");
        if (sz > 0 && sz < 64 * 1024) {
            char* buf = (char*)KernelHeap::Alloc((uint32_t)sz + 1);
            if (buf) {
                int got = KVFS::ReadFile("/apps/firefox/firefox-deps.manifest", buf, (uint32_t)sz);
                if (got > 0) {
                    KVFS::Mkdirs("/system/lib");
                    KVFS::WriteFile("/system/lib/firefox-deps.manifest", buf, (uint32_t)got);
                }
                KernelHeap::Free(buf);
            }
        }
    }
    if (!KVFS::Exists("/system/lib/firefox-deps.manifest")) {
        // fall back to a stamp so the launcher gate passes even if the package
        // omitted the manifest.
        KVFS::WriteString("/system/lib/firefox-deps.manifest",
                          "# firefox deps resolved from /apps/firefox/lib\n");
    }
}

// post-install steps a signed index may name (kpkg_repo.cpp never runs anything else).
static bool kpkg_post_hook(const char* name) {
    if (peq(name, "firefox")) { ff_finalize_install(); return true; }
    return false;
}

// kurono.kpkg.legacy=1: the old unsigned index + manifest installer stays usable (test rig only)
bool g_kpkg_allow_legacy = false;

void PackageManager::AddDefaultPackages() {
    auto add = [](const char* name, const char* ver, const char* desc, const char* cat, PkgState st, unsigned int sz) {
        if (package_count >= PKG_MAX_PACKAGES) return;
        Package& p = packages[package_count++];
        memset(&p, 0, sizeof(Package));
        pcpy(p.name, name, PKG_MAX_NAME);
        pcpy(p.version, ver, (int)sizeof(p.version));
        pcpy(p.latest_version, ver, (int)sizeof(p.latest_version));
        pcpy(p.description, desc, PKG_MAX_DESC);
        pcpy(p.category, cat, (int)sizeof(p.category));
        p.state = st;
        p.size = sz;
        p.dep_count = 0;
    };

    add("kurono-kernel",    "1.0.0", "Kurono hybrid kernel",          "core",    PKG_INSTALLED, 2048);
    add("kurono-shell",     "1.0.0", "Kurono command shell (ksh)",    "core",    PKG_INSTALLED, 128);
    add("kurono-desktop",   "1.0.0", "Desktop environment",           "core",    PKG_INSTALLED, 512);
    add("kvfs",             "1.0.0", "Virtual filesystem",            "core",    PKG_INSTALLED, 64);
    add("kcl",              "1.0.0", "Kurono Command Language",       "core",    PKG_INSTALLED, 96);
    add("ken-security",    "1.0.0", "KEN security engine",          "core",    PKG_INSTALLED, 48);
    add("linux-bridge",     "1.0.0", "Linux command compatibility",   "compat",  PKG_INSTALLED, 128);
    add("windows-bridge",   "1.0.0", "Windows command compatibility", "compat",  PKG_INSTALLED, 128);

    add("bga-driver",       "1.0.0", "Bochs Graphics Adapter driver", "drivers", PKG_INSTALLED, 32);
    add("ps2-keyboard",     "1.0.0", "PS/2 keyboard driver",          "drivers", PKG_INSTALLED, 16);
    add("ps2-mouse",        "1.0.0", "PS/2 mouse driver",             "drivers", PKG_INSTALLED, 16);
    add("pit-timer",        "1.0.0", "PIT timer driver (1kHz)",       "drivers", PKG_INSTALLED, 8);
    add("rtc-driver",       "1.0.0", "CMOS RTC driver",               "drivers", PKG_INSTALLED, 8);
    add("serial-driver",    "1.0.0", "COM1 serial driver",            "drivers", PKG_INSTALLED, 8);

    add("claude",           "-",     "Claude Code (Anthropic official release)", "apps", PKG_AVAILABLE, 319000);
    add("opencode",         "-",     "OpenCode (official release)", "apps", PKG_AVAILABLE, 223000);
    add("calculator",       "1.0.0", "Calculator application",        "apps",    PKG_INSTALLED, 32);
    add("file-browser",     "1.0.0", "File browser application",      "apps",    PKG_INSTALLED, 48);
    add("terminal",         "1.0.0", "Terminal emulator",             "apps",    PKG_INSTALLED, 64);
    add("text-editor",      "1.0.0", "Basic text editor",             "apps",    PKG_INSTALLED, 48);
    add("settings",         "1.0.0", "System settings",               "apps",    PKG_INSTALLED, 32);
    add("task-manager",     "1.0.0", "Process monitor",               "apps",    PKG_INSTALLED, 32);

    add("wifi-driver",      "1.0.0", "WiFi network driver",           "drivers", PKG_AVAILABLE, 64);
    add("ethernet-driver",  "1.0.0", "Ethernet NIC driver",           "drivers", PKG_AVAILABLE, 48);
    add("usb-driver",       "1.2.0", "USB host controller driver",    "drivers", PKG_AVAILABLE, 96);
    add("audio-driver",     "1.0.0", "AC97/HDA audio driver",         "drivers", PKG_AVAILABLE, 64);
    add("ahci-driver",      "1.0.0", "AHCI SATA driver",              "drivers", PKG_AVAILABLE, 48);
    add("nvme-driver",      "1.0.0", "NVMe storage driver",           "drivers", PKG_AVAILABLE, 48);
    add("stb-image",        "2.28.0", "Image decoding library",       "libs",    PKG_INSTALLED, 128);
    add("stb-truetype",     "1.26.0", "TrueType font renderer",       "libs",    PKG_INSTALLED, 96);
    add("tcp-stack",        "1.0.0", "TCP/IP network stack",          "network", PKG_AVAILABLE, 128);
    add("dns-resolver",     "1.0.0", "DNS resolution service",        "network", PKG_AVAILABLE, 32);
    add("http-client",      "1.0.0", "HTTP client",                   "network", PKG_AVAILABLE, 64);
    add("ssh-client",       "1.0.0", "SSH remote client",             "network", PKG_AVAILABLE, 96);
    add("image-viewer",     "1.0.0", "PNG/JPEG viewer",               "apps",    PKG_AVAILABLE, 32);
    add("music-player",     "1.0.0", "Audio player",                  "apps",    PKG_AVAILABLE, 48);
    add("web-browser",      "0.1.0", "Minimal web browser",           "apps",    PKG_AVAILABLE, 256);
    add("games-pack",       "1.0.0", "Tetris, Snake, Minesweeper",    "apps",    PKG_AVAILABLE, 64);
}

Package* PackageManager::FindOrCreate(const char* name) {
    Package* pkg = Find(name);
    if (pkg) return pkg;
    if (package_count >= PKG_MAX_PACKAGES) return nullptr;

    Package& fresh = packages[package_count++];
    memset(&fresh, 0, sizeof(Package));
    pcpy(fresh.name, name, PKG_MAX_NAME);
    pcpy(fresh.category, "repo", (int)sizeof(fresh.category));
    fresh.state = PKG_AVAILABLE;
    return &fresh;
}

int PackageManager::ParseIndexJson(const char* json) {
    if (!json) return 0;
    const char* arr = jfind_key(json, "packages");
    if (!arr) return 0;
    int parsed_count = 0;
    struct Ctx { int* parsed; } ctx{ &parsed_count };
    jforeach_object(arr, [](const char* obj, void* c){
        Ctx* cc = (Ctx*)c;
        char name[PKG_MAX_NAME] = {0};
        char version[16] = {0};
        char desc[PKG_MAX_DESC] = {0};
        jread_string(jfind_key(obj, "name"), name, sizeof(name));
        jread_string(jfind_key(obj, "version"), version, sizeof(version));
        jread_string(jfind_key(obj, "description"), desc, sizeof(desc));
        if (!name[0]) return;
        Package* pkg = PackageManager::FindOrCreate(name);
        if (!pkg) return;
        if (version[0]) {
            pcpy(pkg->latest_version, version, (int)sizeof(pkg->latest_version));
            if (pkg->version[0] == 0) pcpy(pkg->version, version, (int)sizeof(pkg->version));
        }
        if (desc[0]) pcpy(pkg->description, desc, (int)sizeof(pkg->description));
        int p = 0;
        p = pa(pkg->manifest_url, p, (int)sizeof(pkg->manifest_url), "/packages/");
        p = pa(pkg->manifest_url, p, (int)sizeof(pkg->manifest_url), name);
        p = pa(pkg->manifest_url, p, (int)sizeof(pkg->manifest_url), "/manifest.json");
        if (pkg->state != PKG_INSTALLED) pkg->state = PKG_AVAILABLE;
        (*cc->parsed)++;
    }, &ctx);
    return parsed_count;
}

int PackageManager::ParseRepositoryManifest(const char* manifest) {
    if (!manifest || !manifest[0]) return 0;

    char name[PKG_MAX_NAME] = {};
    char version[16] = {};
    char description[PKG_MAX_DESC] = {};
    char category[16] = {};
    char filename[64] = {};
    unsigned int size = 0;
    int parsed = 0;

    auto flush = [&]() {
        if (!name[0]) return;
        Package* pkg = FindOrCreate(name);
        if (!pkg) return;

        if (version[0]) {
            pcpy(pkg->latest_version, version, (int)sizeof(pkg->latest_version));
            if (pkg->version[0] == 0) pcpy(pkg->version, version, (int)sizeof(pkg->version));
        }
        if (description[0]) pcpy(pkg->description, description, PKG_MAX_DESC);
        if (category[0]) pcpy(pkg->category, category, (int)sizeof(pkg->category));
        if (filename[0]) pcpy(pkg->repo_path, filename, (int)sizeof(pkg->repo_path));
        if (size > 0) pkg->size = size;
        if (pkg->state != PKG_INSTALLED) pkg->state = PKG_AVAILABLE;
        parsed++;

        name[0] = 0;
        version[0] = 0;
        description[0] = 0;
        category[0] = 0;
        filename[0] = 0;
        size = 0;
    };

    int pos = 0;
    while (manifest[pos]) {
        if (!g_kpkg_bg_install) KuronoShell::PumpUI();
        char line[256];
        int lp = 0;
        while (manifest[pos] && manifest[pos] != '\n' && lp < (int)sizeof(line) - 1) {
            if (manifest[pos] != '\r') line[lp++] = manifest[pos];
            pos++;
        }
        if (manifest[pos] == '\n') pos++;
        line[lp] = 0;

        if (line[0] == 0) {
            flush();
            continue;
        }

        char* value = line;
        while (*value && *value != ':') value++;
        if (*value != ':') continue;
        *value++ = 0;
        while (*value == ' ' || *value == '\t') value++;
        ptrim(value);

        if (peq(line, "Package")) pcpy(name, value, sizeof(name));
        else if (peq(line, "Version")) pcpy(version, value, sizeof(version));
        else if (peq(line, "Description")) pcpy(description, value, sizeof(description));
        else if (peq(line, "Section")) pcpy(category, value, sizeof(category));
        else if (peq(line, "Filename")) pcpy(filename, value, sizeof(filename));
        else if (peq(line, "Installed-Size") || peq(line, "Size")) size = patoi(value);
    }

    flush();
    return parsed;
}

void PackageManager::Init() {
    package_count = 0;
    pkg_repo_synced = false;
    pkg_last_sync_ok = false;
    pset_sync_message("Repository not synced yet.");
    AddDefaultPackages();
    KpkgRepo::SetPostHook(kpkg_post_hook);
    SerialLogger::Log("PkgMgr: Initialized\r\n");
}

static bool g_repo_lazy_done = false;

void PackageManager::PruneFakeDefaults() {
    int w = 0;
    for (int r = 0; r < package_count; r++) {
        Package& q = packages[r];
        bool fake = !q.v3 && q.state == PKG_AVAILABLE && !peq(q.name, "claude");
        if (fake) continue;
        if (w != r) packages[w] = q;
        w++;
    }
    package_count = w;
}

void PackageManager::AdoptRepoItems() {
    PruneFakeDefaults();
    for (int i = 0; i < KpkgRepo::Count(); i++) {
        const KpkgRepo::Item* it = KpkgRepo::At(i);
        Package* p = FindOrCreate(it->name);
        if (!p) continue;
        const KpkgRepo::Installed* in = KpkgRepo::InstalledFind(it->name);
        bool builtin = !in && KpkgRepo::IsBuiltIn(it);
        pcpy(p->latest_version, it->version, (int)sizeof(p->latest_version));
        pcpy(p->version, in ? in->version : (builtin ? it->version : "-"), (int)sizeof(p->version));
        pcpy(p->description, it->desc, PKG_MAX_DESC);
        pcpy(p->category, it->category[0] ? it->category : "apps", (int)sizeof(p->category));
        pcpy(p->license, it->license, (int)sizeof(p->license));
        pcpy(p->source, it->source, (int)sizeof(p->source));
        pcpy(p->download_url, it->url, (int)sizeof(p->download_url));
        pcpy(p->sha256, it->sha256, (int)sizeof(p->sha256));
        p->size_bytes = it->size;
        p->size = (unsigned int)((it->size + 1023) / 1024);
        p->dep_count = 0;
        for (int d = 0; d < it->ndeps && d < PKG_MAX_DEPS; d++) pcpy(p->deps[p->dep_count++], it->deps[d], PKG_MAX_NAME);
        p->v3 = 1;
        p->builtin = builtin ? 1 : 0;
        p->state = (in || builtin) ? PKG_INSTALLED : PKG_AVAILABLE;
    }
}

void PackageManager::LazyRepo() {
    if (g_repo_lazy_done) return;
    g_repo_lazy_done = true;
    KpkgRepo::SetPostHook(kpkg_post_hook);
    if (!KpkgRepo::Loaded() && KpkgRepo::LoadCached()) AdoptRepoItems();
}

int PackageManager::GetRepoProgress(char* name_out, int name_max, char* phase_out, int phase_max,
                                    unsigned long long* done, unsigned long long* total) {
    KpkgRepo::Progress pr;
    KpkgRepo::GetProgress(&pr);
    if (name_out && name_max > 0) pcpy(name_out, pr.name, name_max);
    if (phase_out && phase_max > 0) pcpy(phase_out, pr.phase, phase_max);
    if (done) *done = pr.done;
    if (total) *total = pr.total;
    return pr.pct;
}

bool PackageManager::UnsignedOn() { return g_kpkg_allow_legacy; }
bool PackageManager::RepoSigned() { return KpkgRepo::Loaded(); }
bool PackageManager::LastMessageShown() { return KpkgRepo::LastMessageShown() && peq(pkg_last_sync_message, KpkgRepo::LastMessage()); }

// the claude code installer downloads anthropic's release and checks its checksum
// from the manifest. nothing is mirrored or bundled, https is done by the ring-3
// downloader, and the binary streams into memory without a file copy or any credential.
static const char* CL_BASE     = "https://downloads.claude.ai/claude-code-releases";
static const char* CL_PLATFORM = "linux-x64-musl";   // the libc kurono's launcher runs
static const char* CL_OPT_BIN  = "/opt/claude/claude";
static const char* CL_RUN_BIN  = "/system/bin/claude-real";
static const char* CL_MARKER   = "/etc/kpkg/claude.version";
static const char* CL_SINK     = "/system/stage/kpkg-sink";
static const uint64_t CL_RANGE = 16ull << 20;

static bool g_cl_changed = false;        // the last InstallClaude call really installed something
static uint8_t* g_cl_sink = nullptr;     // physical buffer the sink node fills
static uint64_t g_cl_sink_cap = 0;
static uint64_t g_cl_sink_base = 0;      // file offset of the range being fetched
static uint64_t g_cl_sink_hi = 0;        // highest byte written + 1 in this range

// vfs write hook of the sink node. it runs inside KVFS::Write, so it only
// copies; progress and ui work happen on the kpkg thread between ranges.
static int cl_sink_write(KVFSNode*, uint32_t off, uint32_t len, const uint8_t* buf) {
    uint64_t at = g_cl_sink_base + off;
    if (!g_cl_sink || at + len > g_cl_sink_cap) return KVFS_ERR_NO_MEM;
    for (uint32_t i = 0; i < len; i++) g_cl_sink[at + i] = buf[i];
    if (at + len > g_cl_sink_hi) g_cl_sink_hi = at + len;
    return (int)len;
}

static void cl_say(const char* s) {
    SerialLogger::Log("[kpkg] claude: ");
    SerialLogger::Log(s);
    SerialLogger::Log("\r\n");
    char b[220];
    int n = pa(b, 0, sizeof(b), s);
    n = pac(b, n, sizeof(b), '\n');
    KuronoShell::EmitIncrementalRange(b, 0, n);
}

static void cl_say_mb(const char* what, uint64_t done, uint64_t total) {
    char b[160];
    int n = pa(b, 0, sizeof(b), what);
    n = pai(b, n, sizeof(b), (unsigned int)(done >> 20));
    n = pa(b, n, sizeof(b), " / ");
    n = pai(b, n, sizeof(b), (unsigned int)(total >> 20));
    n = pa(b, n, sizeof(b), " MB (");
    n = pai(b, n, sizeof(b), total ? (unsigned int)(done * 100 / total) : 0u);
    n = pa(b, n, sizeof(b), "%)");
    cl_say(b);
}

// run /usr/bin/kfetch once. returns its exit code (0 ok), or -1 if it could not
// start. console output (its only chatter) lands in why for the error message.
static int cl_run_kfetch(const char* range, const char* url, const char* outpath,
                         char* why, int why_max) {
    if (why && why_max > 0) why[0] = 0;
    if (!KVFS::Exists("/usr/bin/kfetch")) return -1;
    if (!Userspace::IsReady()) Userspace::Init();
    Process* proc = ElfLoader::LoadELF64FromVFS("/usr/bin/kfetch", "kfetch");
    if (!proc) return -1;
    const char* av[8];
    int ac = 0;
    av[ac++] = "kfetch";
    av[ac++] = "-q";
    if (range) { av[ac++] = "-r"; av[ac++] = range; }
    av[ac++] = url;
    av[ac++] = outpath;
    av[ac] = nullptr;
    const char* envp[] = { "PATH=/usr/bin", "HOME=/root", nullptr };
    LinuxSyscall::ClearConsoleOutput();
    AdminGate::StageLease lease(proc->pid);
    int rc = Userspace::RunProcessWithArgs(proc, av, envp);
    if (why && why_max > 1) {
        int n = LinuxSyscall::ReadConsoleOutput(why, why_max - 1);
        if (n < 0) n = 0;
        why[n] = 0;
        // keep it to one tidy line
        for (int i = 0; i < n; i++) if (why[i] == '\n' || why[i] == '\r') why[i] = ' ';
    }
    Scheduler::DestroyProcess(proc);
    return rc;
}

static const char* cl_kfetch_reason(int rc) {
    switch (rc) {
        case -1: return "the kfetch helper is not in this build";
        case 2:  return "kfetch got a bad url";
        case 3:  return "could not resolve or connect to downloads.claude.ai (is the network up?)";
        case 4:  return "tls handshake with downloads.claude.ai failed (check the clock)";
        case 5:  return "downloads.claude.ai answered with an http error";
        case 6:  return "the download was cut short";
        default: return "the download helper failed";
    }
}

// small text download into buf (nul terminated). returns length or -1.
static int cl_fetch_small(const char* url, char* buf, int max, char* why, int why_max) {
    static const char* tmp = "/system/stage/kpkg-claude.txt";
    KVFS::Mkdirs("/system/stage");

    KVFS::Unlink(tmp);
    int rc = cl_run_kfetch(nullptr, url, tmp, why, why_max);
    if (rc != 0) { KVFS::Unlink(tmp); pset_sync_message(cl_kfetch_reason(rc)); return -1; }
    int n = KVFS::ReadFile(tmp, buf, (uint32_t)(max - 1));
    KVFS::Unlink(tmp);
    if (n < 0) n = 0;
    buf[n] = 0;
    return n;
}

static bool cl_is_version(const char* s) {
    // ^[0-9]+\.[0-9]+\.[0-9]+ then only url-safe version suffix characters
    int i = 0, parts = 0;
    while (parts < 3) {
        int d = 0;
        while (s[i] >= '0' && s[i] <= '9') { i++; d++; }
        if (!d) return false;
        parts++;
        if (parts < 3) { if (s[i] != '.') return false; i++; }
    }
    for (; s[i]; i++) {
        char c = s[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  c == '.' || c == '-' || c == '+';
        if (!ok) return false;
    }
    return true;
}

// pull "checksum" (64 lowercase hex) and "size" out of platforms[CL_PLATFORM]
// without a json library: find the platform key, then stay inside its object.
static bool cl_manifest_entry(const char* js, char hex[65], uint64_t* size) {
    char key[40];
    int kn = pa(key, 0, sizeof(key), "\"");
    kn = pa(key, kn, sizeof(key), CL_PLATFORM);
    kn = pa(key, kn, sizeof(key), "\"");
    int ki = -1;
    for (int i = 0; js[i]; i++) {
        bool m = true;
        for (int k = 0; k < kn; k++) if (js[i + k] != key[k]) { m = false; break; }
        if (m) { ki = i + kn; break; }
    }
    if (ki < 0) return false;
    const char* p = js + ki;
    while (*p && *p != '{') p++;
    if (*p != '{') return false;
    const char* end = p;
    while (*end && *end != '}') end++;
    hex[0] = 0; *size = 0;
    for (const char* q = p; q < end; q++) {
        if (q[0] == '"' && q[1] == 'c' && q[2] == 'h' && q[3] == 'e' && q[4] == 'c' && q[5] == 'k' &&
            q[6] == 's' && q[7] == 'u' && q[8] == 'm' && q[9] == '"') {
            const char* v = q + 10;
            while (v < end && *v != '"') v++;
            if (v >= end) return false;
            v++;
            int n = 0;
            while (v + n < end && n < 64 && ((v[n] >= '0' && v[n] <= '9') || (v[n] >= 'a' && v[n] <= 'f'))) { hex[n] = v[n]; n++; }
            if (n != 64 || v[n] != '"') return false;
            hex[64] = 0;
        } else if (q[0] == '"' && q[1] == 's' && q[2] == 'i' && q[3] == 'z' && q[4] == 'e' && q[5] == '"') {
            const char* v = q + 6;
            while (v < end && (*v == ' ' || *v == ':' || *v == '\t' || *v == '\r' || *v == '\n')) v++;
            uint64_t s = 0; int d = 0;
            while (v < end && *v >= '0' && *v <= '9') { s = s * 10 + (uint64_t)(*v - '0'); v++; d++; }
            if (d) *size = s;
        }
    }
    return hex[0] && *size;
}

// the marker holds "<version> <sha256> <size>\n". version is what is installed.
static bool cl_read_marker(char ver[16], char hex[65], uint64_t* size) {
    char b[200];
    int n = KVFS::ReadFile(CL_MARKER, b, sizeof(b) - 1);
    if (n <= 0) return false;
    b[n] = 0;
    int i = 0, o = 0;
    while (b[i] && b[i] != ' ' && o < 15) ver[o++] = b[i++];
    ver[o] = 0;
    while (b[i] == ' ') i++;
    o = 0;
    while (b[i] && b[i] != ' ' && o < 64) hex[o++] = b[i++];
    hex[o] = 0;
    while (b[i] == ' ') i++;
    uint64_t s = 0;
    while (b[i] >= '0' && b[i] <= '9') { s = s * 10 + (uint64_t)(b[i] - '0'); i++; }
    *size = s;
    return ver[0] != 0;
}

void PackageManager::RefreshClaudeState() {
    Package* pkg = FindOrCreate("claude");
    if (!pkg) return;
    char ver[16], hex[65]; uint64_t sz = 0;
    if (cl_read_marker(ver, hex, &sz)) {
        pcpy(pkg->version, ver, (int)sizeof(pkg->version));
        pcpy(pkg->latest_version, ver, (int)sizeof(pkg->latest_version));
        pcpy(pkg->sha256, hex, (int)sizeof(pkg->sha256));
        pkg->state = PKG_INSTALLED;
    } else if (pkg->state == PKG_INSTALLED) {
        pkg->state = PKG_AVAILABLE;
    }
    pcpy(pkg->description, "Claude Code (Anthropic official release)", PKG_MAX_DESC);
    pcpy(pkg->category, "apps", (int)sizeof(pkg->category));
}

bool PackageManager::InstallClaude(const char* channel, bool only_if_newer) {
    g_cl_changed = false;
    RefreshClaudeState();
    if (!channel || !channel[0]) channel = "latest";
    if (!TCPStack::IsUp()) { pset_sync_message("The network is not up yet; try again in a moment."); return false; }
    if (!KVFS::Exists("/usr/bin/kfetch")) {
        pset_sync_message("This build has no kfetch helper (needs musl-gcc at build time).");
        return false;
    }

    char why[300];
    char url[260];
    char ver[64];

    // a pinned x.y.z skips the version lookup, like install.sh.
    if (cl_is_version(channel)) {
        pcpy(ver, channel, (int)sizeof(ver));
    } else if (peq(channel, "latest") || peq(channel, "stable")) {
        cl_say("checking the newest release at downloads.claude.ai ...");
        int u = pa(url, 0, sizeof(url), CL_BASE);
        u = pac(url, u, sizeof(url), '/');
        u = pa(url, u, sizeof(url), channel);
        char vb[64];
        int n = cl_fetch_small(url, vb, sizeof(vb), why, sizeof(why));
        if (n < 0) return false;
        int a = 0, e = n;
        while (a < e && (vb[a] == ' ' || vb[a] == '\r' || vb[a] == '\n' || vb[a] == '\t')) a++;
        while (e > a && (vb[e - 1] == ' ' || vb[e - 1] == '\r' || vb[e - 1] == '\n' || vb[e - 1] == '\t')) e--;
        if (e - a <= 0 || e - a >= (int)sizeof(ver)) { pset_sync_message("downloads.claude.ai returned no version."); return false; }
        for (int i = 0; i < e - a; i++) ver[i] = vb[a + i];
        ver[e - a] = 0;
        // an html error page or anything else that is not a version stops here
        if (!cl_is_version(ver)) {
            pset_sync_message("downloads.claude.ai returned something that is not a version number.");
            return false;
        }
    } else {
        pset_sync_message("Usage: kpkg install claude [latest|stable|X.Y.Z]");
        return false;
    }

    // 2. already there?
    char have_ver[16], have_hex[65]; uint64_t have_sz = 0;
    bool have = cl_read_marker(have_ver, have_hex, &have_sz) &&
                PersistStore::ClaudeImage(nullptr, nullptr, false);
    if (have && peq(have_ver, ver)) {
        char b[120];
        int n = pa(b, 0, sizeof(b), "Claude Code ");
        n = pa(b, n, sizeof(b), ver);
        n = pa(b, n, sizeof(b), " is already installed and current.");
        pset_sync_message(b);
        cl_say(b);
        return true;
    }
    if (only_if_newer && !have) {
        pset_sync_message("Claude Code is not installed; run: kpkg install claude");
        return false;
    }
    {
        char b[160];
        int n = pa(b, 0, sizeof(b), "version ");
        n = pa(b, n, sizeof(b), ver);
        if (have) { n = pa(b, n, sizeof(b), " (installed: "); n = pa(b, n, sizeof(b), have_ver); n = pac(b, n, sizeof(b), ')'); }
        cl_say(b);
    }

    // 3. manifest: platform entry with the sha256 and the size.
    int u = pa(url, 0, sizeof(url), CL_BASE);
    u = pac(url, u, sizeof(url), '/');
    u = pa(url, u, sizeof(url), ver);
    u = pa(url, u, sizeof(url), "/manifest.json");
    static char manifest[6000];
    int mn = cl_fetch_small(url, manifest, sizeof(manifest), why, sizeof(why));
    if (mn < 0) return false;
    char want_hex[65]; uint64_t want_size = 0;
    if (!cl_manifest_entry(manifest, want_hex, &want_size)) {
        pset_sync_message("The release manifest has no linux-x64-musl entry (or it is malformed).");
        return false;
    }
    if (want_size < (64ull << 20) || want_size > (1024ull << 20)) {
        pset_sync_message("The manifest size for the binary is implausible; refusing.");
        return false;
    }
    {
        char b[160];
        int n = pa(b, 0, sizeof(b), "platform ");
        n = pa(b, n, sizeof(b), CL_PLATFORM);
        n = pa(b, n, sizeof(b), ", ");
        n = pai(b, n, sizeof(b), (unsigned int)(want_size >> 20));
        n = pa(b, n, sizeof(b), " MB, sha256 ");
        for (int i = 0; i < 16; i++) n = pac(b, n, sizeof(b), want_hex[i]);
        n = pa(b, n, sizeof(b), "...");
        cl_say(b);
    }

    // 4. one physical buffer for the whole binary, filled range by range.
    if (!PMM::ImageWindowFullyReserved() && !PMM::TryReserveImageWindow())
        cl_say("note: the fixed-image memory window is busy; reboot before running claude");
    uint64_t alloc = (want_size + 4095) & ~4095ull;
    uint8_t* buf = (uint8_t*)PMM::AllocBytes((size_t)alloc); TaskMem::ChargeFrames(buf, (size_t)alloc);
    if (!buf) { pset_sync_message("Not enough free memory for the Claude Code binary."); return false; }

    KVFS::Mkdirs("/system/stage");
    KVFS::Unlink(CL_SINK);
    KVFS::CreateFile(CL_SINK);
    KVFSNode* sink = KVFS::Resolve(CL_SINK);
    if (!sink) { TaskMem::UnchargeFrames(buf); PMM::FreeBytes(buf, (size_t)alloc); pset_sync_message("Could not create the download sink."); return false; }
    g_cl_sink = buf; g_cl_sink_cap = want_size; g_cl_sink_base = 0; g_cl_sink_hi = 0;
    sink->dev_write = cl_sink_write;

    u = pa(url, 0, sizeof(url), CL_BASE);
    u = pac(url, u, sizeof(url), '/');
    u = pa(url, u, sizeof(url), ver);
    u = pac(url, u, sizeof(url), '/');
    u = pa(url, u, sizeof(url), CL_PLATFORM);
    u = pa(url, u, sizeof(url), "/claude");

    cl_say("downloading from downloads.claude.ai (https) ...");
    bool ok = true;
    uint64_t t0 = Timer::GetRealMs64();
    uint64_t next_report = 0;
    for (uint64_t first = 0; first < want_size && ok; first += CL_RANGE) {
        uint64_t last = first + CL_RANGE - 1;
        if (last >= want_size) last = want_size - 1;
        char rng[48];
        int r = pai(rng, 0, sizeof(rng), (unsigned int)first);
        r = pac(rng, r, sizeof(rng), '-');
        r = pai(rng, r, sizeof(rng), (unsigned int)last);
        int rc = -2;
        for (int attempt = 0; attempt < 3; attempt++) {
            if (KuronoShell::IsCommandCancelRequested()) { rc = -3; break; }
            g_cl_sink_base = first; g_cl_sink_hi = 0;
            rc = cl_run_kfetch(rng, url, CL_SINK, why, sizeof(why));
            if (rc == 0 && g_cl_sink_hi == last + 1) break;
            if (rc == 0) rc = 6;     // exit 0 but the range did not land whole
            SerialLogger::Log("[kpkg] claude: range failed, retrying: ");
            SerialLogger::Log(why);
            SerialLogger::Log("\r\n");
            if (!g_kpkg_bg_install) KuronoShell::PumpUI();
        }
        if (rc != 0) {
            pset_sync_message(rc == -3 ? "Install interrupted (Ctrl+C)." : cl_kfetch_reason(rc));
            ok = false;
            break;
        }
        if (first >= next_report || last + 1 == want_size) {
            cl_say_mb("downloaded ", last + 1, want_size);
            next_report = first + (48ull << 20);
        }
        if (!g_kpkg_bg_install) KuronoShell::PumpUI();
    }
    sink->dev_write = nullptr;
    KVFS::Unlink(CL_SINK);
    g_cl_sink = nullptr;
    if (!ok) { TaskMem::UnchargeFrames(buf); PMM::FreeBytes(buf, (size_t)alloc); return false; }
    {
        uint64_t ms = Timer::GetRealMs64() - t0;
        char b[120];
        int n = pa(b, 0, sizeof(b), "download took ");
        n = pai(b, n, sizeof(b), (unsigned int)(ms / 1000));
        n = pa(b, n, sizeof(b), " s");
        cl_say(b);
    }

    // 5. verify. the hash is computed here in the kernel over the buffer, not
    // taken from the helper; a mismatch installs nothing.
    cl_say("verifying sha256 ...");
    sha256_ctx sc;
    sha_init(&sc);
    for (uint64_t off = 0; off < want_size; ) {
        uint64_t n = want_size - off;
        if (n > (8ull << 20)) n = 8ull << 20;
        sha_update(&sc, buf + off, (int)n);
        off += n;
        if (!g_kpkg_bg_install) KuronoShell::PumpUI();
    }
    uint8_t dg[32];
    char got_hex[65];
    sha_final(&sc, dg);
    sha_hex(dg, got_hex);
    if (!peq(got_hex, want_hex)) {
        SerialLogger::Log("[kpkg] claude: sha256 MISMATCH got ");
        SerialLogger::Log(got_hex);
        SerialLogger::Log(" want ");
        SerialLogger::Log(want_hex);
        SerialLogger::Log("\r\n");
        TaskMem::UnchargeFrames(buf); PMM::FreeBytes(buf, (size_t)alloc);
        pset_sync_message("Checksum verification failed: the download does not match the release manifest. Nothing was installed.");
        return false;
    }
    if (buf[0] != 0x7F || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F') {
        TaskMem::UnchargeFrames(buf); PMM::FreeBytes(buf, (size_t)alloc);
        pset_sync_message("The verified download is not an ELF file; nothing was installed.");
        return false;
    }
    cl_say("sha256 matches the release manifest");

    // 6. install. both vfs nodes borrow the one buffer (no copy). /opt/claude
    // is what the volume store saves, /system/bin/claude is what the launcher
    // runs. an older image from this boot is left allocated: a claude that is
    // running may still be mapped from it, and it is released at reboot.
    KVFS::Mkdirs("/opt/claude");
    KVFS::Mkdirs("/system/bin");
    // on a data volume the file is written beside the old one and renamed, so a power
    // cut leaves the old program or the new one
    static const char* const CL_OPT_NEW = "/opt/claude/claude.new";
    bool vol = VfsWalk::OnMount("/opt/claude");
    int wr = KVFS::WriteFileStatic(vol ? CL_OPT_NEW : CL_OPT_BIN, buf, (uint32_t)want_size);
    if (vol && wr == KVFS_OK && DataFs::Sync() != 0) wr = -1;
    if (vol && wr == KVFS_OK) wr = KVFS::Move(CL_OPT_NEW, CL_OPT_BIN);
    if (vol && wr != KVFS_OK) KVFS::Unlink(CL_OPT_NEW);
    if (wr != KVFS_OK ||
        KVFS::WriteFileStatic(CL_RUN_BIN, buf, (uint32_t)want_size) != KVFS_OK) {
        pset_sync_message("Could not register the binary in the vfs.");
        return false;
    }
    KVFS::Chmod(CL_OPT_BIN, 0755);
    KVFS::Chmod(CL_RUN_BIN, 0755);
    ClaudeHost::AdoptImage(buf, want_size);

    KVFS::Mkdirs("/etc/kpkg");
    KVFS::Unlink("/etc/kpkg/claude.removed");
    {
        char m[200];
        int n = pa(m, 0, sizeof(m), ver);
        n = pac(m, n, sizeof(m), ' ');
        n = pa(m, n, sizeof(m), want_hex);
        n = pac(m, n, sizeof(m), ' ');
        n = pai(m, n, sizeof(m), (unsigned int)want_size);
        n = pac(m, n, sizeof(m), '\n');
        KVFS::WriteString(CL_MARKER, m);
    }

    bool was_installed = have;
    Package* pkg = FindOrCreate("claude");
    if (pkg) {
        char vshort[16];
        pcpy(vshort, ver, (int)sizeof(vshort));
        pcpy(pkg->version, vshort, (int)sizeof(pkg->version));
        pcpy(pkg->latest_version, vshort, (int)sizeof(pkg->latest_version));
        pcpy(pkg->sha256, want_hex, (int)sizeof(pkg->sha256));
        pcpy(pkg->description, "Claude Code (Anthropic official release)", PKG_MAX_DESC);
        pcpy(pkg->category, "apps", (int)sizeof(pkg->category));
        pkg->size = (unsigned int)(want_size >> 10);
        pkg->state = PKG_INSTALLED;
        if (!was_installed) pregister_installed(pkg);
    }

    // 7. persist so it survives a reboot (the marker under /etc also changes
    // the volume fingerprint, so the save is never skipped as "unchanged").
    if (DataFs::Active() && !DataFs::ReadOnly()) {
        DataFs::SyncAll();   // /opt/claude is a file on the data volume
        cl_say("saved; it will still be here after a reboot");
    } else if (PersistStore::Available()) {
        cl_say("saving to the persistent store ...");
        if (PersistStore::SaveTree() && PersistStore::ClaudeImage(nullptr, nullptr, false)) {
            cl_say("saved; it will still be here after a reboot");
        } else {
            cl_say("could not save to the persistent store; it is installed for this boot only");
        }
    } else {
        cl_say("no persistent store on this boot; it is installed for this boot only");
    }
    pset_sync_message("Claude Code installed from downloads.claude.ai.");
    g_cl_changed = true;
    return true;
}

bool PackageManager::RemoveClaude() {
    RefreshClaudeState();
    static const uint8_t gone[1] = { 0 };
    bool had = KVFS::Exists(CL_MARKER) || PersistStore::ClaudeImage(nullptr, nullptr, false);
    if (!had) { pset_sync_message("Claude Code is not installed."); return false; }
    // point both nodes at a 1 byte static so the volume store saves "empty" and
    // the buffer can go; the nodes are kept, not unlinked, because freeing a
    // borrowed buffer through a node is not safe.
    KVFS::Mkdirs("/opt/claude");
    KVFS::WriteFileStatic(CL_OPT_BIN, gone, 1);
    KVFS::WriteFileStatic(CL_RUN_BIN, gone, 1);
    ClaudeHost::AdoptImage(nullptr, 0);
    KVFS::Unlink(CL_MARKER);
    KVFS::Mkdirs("/etc/kpkg");
    KVFS::WriteString("/etc/kpkg/claude.removed", "removed\n");   // changes the volume fingerprint
    Package* pkg = FindOrCreate("claude");
    if (pkg) pkg->state = PKG_AVAILABLE;
    if (PersistStore::Available()) PersistStore::SaveTree();
    pset_sync_message("Claude Code removed.");
    return true;
}

#include "kpkg_opencode.inc"

bool PackageManager::Install(const char* name) { return InstallForce(name, false); }

bool PackageManager::InstallForce(const char* name, bool force) {
    if (peq(name, "claude")) return InstallClaude("latest", false);
    if (peq(name, "opencode")) return InstallOpenCode("latest");
    // a package the signed v3 index lists is installed by kpkg_repo.cpp: signature,
    // per-chunk checksums, resumable streaming, dependencies.
    LazyRepo();
    // firefox first: the FIREFOX.TAR root file on the KURONO partition needs no network. otherwise the package comes
    // through the repository engine (the signed index's entry, or the same package compiled into the kernel when no
    // index is loaded: per chunk checksums, resumable). the launcher must not wait on an index fetch, an older
    // server has no signed index at all.
    bool is_ff = peq(name, "firefox") || peq(name, "firefox-esr");
    if (is_ff) {
        name = "firefox";
        if (!g_ff_nolocal) {
            int lr = ff_local_install();
            if (lr == 1) {
                KpkgRepo::DropHalf("firefox");
                ff_finalize_install();
                Package* fp = FindOrCreate("firefox");
                if (fp) {
                    pcpy(fp->version, "140.11.0esr", (int)sizeof(fp->version));
                    pcpy(fp->latest_version, "140.11.0esr", (int)sizeof(fp->latest_version));
                    pcpy(fp->description, "Firefox 140.11.0esr (musl/Wayland)", PKG_MAX_DESC);
                    pcpy(fp->category, "apps", (int)sizeof(fp->category));
                    fp->state = PKG_INSTALLED;
                    pregister_installed(fp);
                }
                pset_sync_message("firefox installed from FIREFOX.TAR on the KURONO partition");
                return true;
            }
            if (lr < 0) return false;
        }
        bool ok = (KpkgRepo::Loaded() && KpkgRepo::Find("firefox")) ? KpkgRepo::Install("firefox", force)
                                                                     : KpkgRepo::InstallBuiltin("firefox", force);
        pset_sync_message(KpkgRepo::LastMessage());
        AdoptRepoItems();
        if (ok || !g_kpkg_allow_legacy) return ok;
        // kurono.kpkg.legacy=1 only: the old pinned plain-http stream as a last resort
        if (!ff_stream_install()) return false;
        ff_finalize_install();
        return true;
    }
    if (!KpkgRepo::Loaded() && !pkg_repo_synced) SyncRepository();
    if (KpkgRepo::Loaded() && KpkgRepo::Find(name)) {
        bool ok = KpkgRepo::Install(name, force);
        pset_sync_message(KpkgRepo::LastMessage());
        AdoptRepoItems();
        return ok;
    }
    if (!g_kpkg_allow_legacy) {
        char m[160]; int p = pa(m, 0, sizeof(m), "No package '");
        p = pa(m, p, sizeof(m), name);
        pa(m, p, sizeof(m), "' in the signed repository (unsigned installs are off).");
        if (KpkgRepo::Loaded()) { pset_sync_message(m); return false; }
        // no verified index at all: say why instead of "not found"
        pset_sync_message(KpkgRepo::LastMessage());
        return false;
    }
    Package* pkg = Find(name);
    if (!pkg) {
        if (!SyncRepository()) return false;
        pkg = Find(name);
        if (!pkg) {
            pset_sync_message("Package was not found in the local or remote index.");
            return false;
        }
    }
    if (pkg->state == PKG_INSTALLED) return true;
    if (!pkg_repo_synced && !SyncRepository()) return false;

    for (int i = 0; i < pkg->dep_count; i++) {
        if (!Install(pkg->deps[i])) return false;
    }
    if (!pfetch_package_payload(pkg)) return false;

    pkg->state = PKG_INSTALLED;
    if (pkg->latest_version[0]) pcpy(pkg->version, pkg->latest_version, (int)sizeof(pkg->version));
    pset_sync_message("Package installed from kurono.satorut.com.");
    return true;
}

bool PackageManager::InstallKro(const char* path, char* app_name_out, int app_name_max,
                                char* entry_path_out, int entry_path_max) {
    if (app_name_out && app_name_max > 0) app_name_out[0] = 0;
    if (entry_path_out && entry_path_max > 0) entry_path_out[0] = 0;
    if (!path || !path[0]) {
        pset_sync_message("kro install path was empty.");
        return false;
    }
    if (!KVFS::Exists(path)) {
        pset_sync_message("kro file was not found.");
        return false;
    }

    int payload_len = KVFS::GetFileSize(path);
    if (payload_len <= 0) {
        pset_sync_message("kro file is empty or unreadable.");
        return false;
    }

    char* payload = (char*)KernelHeap::Alloc((uint32_t)payload_len + 1u);
    if (!payload) {
        pset_sync_message("Not enough heap for kro payload.");
        return false;
    }

    int got = KVFS::ReadFile(path, payload, (uint32_t)payload_len);
    if (got != payload_len) {
        KernelHeap::Free(payload);
        pset_sync_message("Failed to read kro payload from disk.");
        return false;
    }

    KroManifestInfo info;
    char err[160];
    if (!pkro_scan_archive((const uint8_t*)payload, got, path, &info, err, (int)sizeof(err))) {
        KernelHeap::Free(payload);
        pset_sync_message(err);
        return false;
    }

    PathBuf app_root;
    if (!app_root.ok()) { KernelHeap::Free(payload); pset_sync_message("Not enough memory."); return false; }
    int rp = 0;
    rp = pa(app_root, rp, KVFS_MAX_PATH, "/apps/");
    rp = pa(app_root, rp, KVFS_MAX_PATH, info.app_name);

    if (!pkro_extract_archive((const uint8_t*)payload, got, app_root, err, (int)sizeof(err))) {
        KernelHeap::Free(payload);
        pset_sync_message(err);
        return false;
    }

    PathBuf entry_path;
    if (!entry_path.ok()) { KernelHeap::Free(payload); pset_sync_message("Not enough memory."); return false; }
    int ep = 0;
    ep = pa(entry_path, ep, KVFS_MAX_PATH, app_root);
    if (ep == 0 || entry_path[ep - 1] != '/') ep = pac(entry_path, ep, KVFS_MAX_PATH, '/');
    ep = pa(entry_path, ep, KVFS_MAX_PATH, info.app_entry);
    if (!KVFS::Exists(entry_path)) {
        KernelHeap::Free(payload);
        pset_sync_message("kro app entry was not found after extraction.");
        return false;
    }

    Package* pkg = FindOrCreate(info.app_name);
    if (!pkg) {
        KernelHeap::Free(payload);
        pset_sync_message("Package registry is full; cannot register kro app.");
        return false;
    }

    bool was_installed = (pkg->state == PKG_INSTALLED);
    pcpy(pkg->name, info.app_name, PKG_MAX_NAME);
    pcpy(pkg->version, info.app_version, (int)sizeof(pkg->version));
    pcpy(pkg->latest_version, info.app_version, (int)sizeof(pkg->latest_version));
    pcpy(pkg->description, "Kurono Runtime Object app", PKG_MAX_DESC);
    pcpy(pkg->category, "apps", (int)sizeof(pkg->category));
    pkg->repo_path[0] = 0;
    pkg->manifest_url[0] = 0;
    pkg->download_url[0] = 0;
    pkg->sha256[0] = 0;
    pkg->dep_count = 0;
    pkg->state = PKG_INSTALLED;
    pkg->size = (unsigned int)(payload_len / 1024) + 1u;

    pwrite_package_record(pkg, payload, payload_len, "payload.kro");
    if (!was_installed) pregister_installed(pkg);

    if (app_name_out && app_name_max > 0) pcpy(app_name_out, info.app_name, app_name_max);
    if (entry_path_out && entry_path_max > 0) pcpy(entry_path_out, entry_path, entry_path_max);

    KernelHeap::Free(payload);
    pset_sync_message("Local .kro app installed.");
    return true;
}

bool PackageManager::Remove(const char* name) { return RemoveForce(name, false); }

bool PackageManager::RemoveForce(const char* name, bool force) {
    if (peq(name, "claude")) return RemoveClaude();
    if (peq(name, "opencode")) return RemoveOpenCode();
    LazyRepo();
    if (KpkgRepo::InstalledFind(name) || (KpkgRepo::Loaded() && KpkgRepo::Find(name))) {
        bool ok = KpkgRepo::Remove(name, force);
        pset_sync_message(KpkgRepo::LastMessage());
        AdoptRepoItems();
        return ok;
    }
    Package* pkg = Find(name);
    if (!pkg || pkg->state != PKG_INSTALLED) return false;
    if (peq(pkg->category, "core")) return false;
    // the files too: this only changed the state in the list and reported success. a
    // package of the old format is one tree under /apps.
    char dir[96]; int dp = pa(dir, 0, sizeof(dir), "/apps/");
    pa(dir, dp, sizeof(dir), name);
    PersistStore::RestoreApps();
    if (!name[0] || !KVFS::IsDir(dir)) {
        pset_sync_message("This package has no uninstaller; nothing was removed.");
        return false;
    }
    VfsWalk::RmTree(dir);
    if (peq(name, "firefox")) KVFS::Unlink("/system/lib/firefox-deps.manifest");
    pkg->state = PKG_AVAILABLE;
    if (PersistStore::Available()) { PersistStore::SaveTree(); PersistStore::HasPersistedFirefox(); }
    return true;
}

bool PackageManager::Update(const char* name) {
    LazyRepo();
    if (KpkgRepo::InstalledFind(name)) {
        bool ok = KpkgRepo::Update(name);
        pset_sync_message(KpkgRepo::LastMessage());
        AdoptRepoItems();
        return ok;
    }
    Package* pkg = Find(name);
    if (!pkg || pkg->state != PKG_INSTALLED) {
        pset_sync_message("Package is not installed.");
        return false;
    }
    if (!g_kpkg_allow_legacy) {
        pset_sync_message("That package is not in the signed repository; unsigned updates are off.");
        return false;
    }
    if (!pkg_repo_synced && !SyncRepository()) return false;
    if (!pkg->latest_version[0] || peq(pkg->version, pkg->latest_version)) {
        pset_sync_message("Package is already up to date.");
        return true;
    }

    pkg->state = PKG_UPDATING;
    if (!pfetch_package_payload(pkg)) {
        pkg->state = PKG_BROKEN;
        return false;
    }
    pcpy(pkg->version, pkg->latest_version, (int)sizeof(pkg->version));
    pkg->state = PKG_INSTALLED;
    pset_sync_message("Package updated from kurono.satorut.com.");
    return true;
}

bool PackageManager::UpdateAll() {
    if (!SyncRepository()) return false;
    bool ok = true;
    if (KpkgRepo::Loaded()) {
        int n = 0;
        ok = KpkgRepo::UpdateAll(&n);
        pset_sync_message(KpkgRepo::LastMessage());
        AdoptRepoItems();
        return ok;
    }
    if (!g_kpkg_allow_legacy) return false;
    for (int i = 0; i < package_count; i++) {
        if (!g_kpkg_bg_install) KuronoShell::PumpUI();
        if (packages[i].state == PKG_INSTALLED &&
            packages[i].latest_version[0] &&
            !peq(packages[i].version, packages[i].latest_version)) {
            if (!Update(packages[i].name)) ok = false;
        }
    }
    return ok;
}

bool PackageManager::SyncRepository() {
    pkg_repo_synced = false;
    pkg_last_sync_ok = false;
    KpkgRepo::SetPostHook(kpkg_post_hook);
    g_repo_lazy_done = true;
    {
        // the signed v3 index first. a bad signature, an older serial or a malformed index is final:
        // there is no fallback to an unsigned list. only "no v3 index reachable" falls through.
        bool v3 = KpkgRepo::Sync(true);
        if (v3) {
            AdoptRepoItems();
            pkg_repo_synced = true;
            pkg_last_sync_ok = true;
            pset_sync_message(KpkgRepo::LastMessage());
            NotificationManager::Post("kpkg", "repository sync complete", NotificationManager::ICON_SUCCESS, 4000);
            return true;
        }
        pset_sync_message(KpkgRepo::LastMessage());
        if (KpkgRepo::LastFailure() == 2) {
            NotificationManager::Post("kpkg", pkg_last_sync_message, NotificationManager::ICON_ERROR, 5000);
            return false;
        }
        if (KpkgRepo::Loaded() || KpkgRepo::LoadCached()) {
            // offline: the last verified index keeps working
            AdoptRepoItems();
            char m[200]; int p = pa(m, 0, sizeof(m), "Offline: using the last verified index (serial ");
            p = pai(m, p, sizeof(m), KpkgRepo::Serial());
            p = pa(m, p, sizeof(m), "). ");
            pa(m, p, sizeof(m), KpkgRepo::LastMessage());
            pset_sync_message(m);
            return false;
        }
        // nothing verified to fall back to. the old unsigned index and installer are for test rigs only
        // (kurono.kpkg.legacy=1): a network that drops the signature file must not be able to turn them on.
        if (!g_kpkg_allow_legacy) {
            NotificationManager::Post("kpkg", pkg_last_sync_message, NotificationManager::ICON_ERROR, 5000);
            return false;
        }
    }

    for (int i = 0; i < package_count; i++) {
        pcpy(packages[i].latest_version, packages[i].version, (int)sizeof(packages[i].latest_version));
        packages[i].repo_path[0] = 0;
        packages[i].manifest_url[0] = 0;
        packages[i].download_url[0] = 0;
        packages[i].sha256[0] = 0;
    }

    char* manifest = (char*)KernelHeap::Alloc(PKG_HTTP_BUFFER_MAX + 1);
    if (!manifest) {
        pset_sync_message("Not enough heap for repository manifest.");
        return false;
    }

    bool synced = false;
    int parsed = 0;

    // try the modern JSON index first.
    {
        int status = 0, body_len = 0;
        if (phttp_get(PKG_REPOSITORY_HOST, PKG_INDEX_PATH, manifest, PKG_HTTP_BUFFER_MAX + 1, &status, &body_len)
            && status == 200) {
            parsed = ParseIndexJson(manifest);
            if (parsed > 0) {
                KVFS::Mkdirs("/var/lib/kpkg");
                KVFS::WriteFile("/var/lib/kpkg/index.json", manifest, (uint32_t)body_len);
                synced = true;

                char msg[160];
                int p = 0;
                p = pa(msg, p, sizeof(msg), "Synced ");
                p = pai(msg, p, sizeof(msg), (unsigned int)parsed);
                p = pa(msg, p, sizeof(msg), " packages from ");
                p = pa(msg, p, sizeof(msg), PKG_REPOSITORY_HOST);
                p = pa(msg, p, sizeof(msg), " (index.json).");
                pset_sync_message(msg);
            }
        }
    }

    // fallback: the Debian-style index.
    if (!synced) {
    for (int i = 0; i < PKG_REPOSITORY_PATH_COUNT; i++) {
        int status = 0;
        int body_len = 0;
        if (!phttp_get(PKG_REPOSITORY_HOST, PKG_REPOSITORY_PATHS[i], manifest, PKG_HTTP_BUFFER_MAX + 1, &status, &body_len)) {
            continue;
        }
        if (status != 200) {
            pset_sync_message_http("Repository returned", status, PKG_REPOSITORY_PATHS[i]);
            continue;
        }

        parsed = ParseRepositoryManifest(manifest);
        if (parsed <= 0) {
            pset_sync_message("Repository index format was not recognized.");
            continue;
        }

        KVFS::Mkdirs("/var/lib/kpkg");
        KVFS::WriteFile("/var/lib/kpkg/Packages", manifest, (uint32_t)body_len);
        synced = true;

        char msg[160];
        int p = 0;
        p = pa(msg, p, sizeof(msg), "Synced ");
        p = pai(msg, p, sizeof(msg), (unsigned int)parsed);
        p = pa(msg, p, sizeof(msg), " packages from ");
        p = pa(msg, p, sizeof(msg), PKG_REPOSITORY_HOST);
        p = pa(msg, p, sizeof(msg), ".");
        pset_sync_message(msg);
        break;
    }
    } // end if (!synced) fallback

    KernelHeap::Free(manifest);
    pkg_repo_synced = synced;
    pkg_last_sync_ok = synced;
    // surface the sync outcome as a toast for the desktop.
    if (synced)
        NotificationManager::Post("kpkg", "repository sync complete",
                                  NotificationManager::ICON_SUCCESS, 4000);
    else
        NotificationManager::Post("kpkg", pkg_last_sync_message,
                                  NotificationManager::ICON_ERROR, 5000);
    return synced;
}

Package* PackageManager::Find(const char* name) {
    for (int i = 0; i < package_count; i++) {
        if (peq(packages[i].name, name)) return &packages[i];
    }
    return nullptr;
}

int PackageManager::Search(const char* pattern, Package** results, int max_results) {
    LazyRepo();
    int count = 0;
    for (int i = 0; i < package_count && count < max_results; i++) {
        if (pcontains(packages[i].name, pattern) || pcontains(packages[i].description, pattern)) {
            results[count++] = &packages[i];
        }
    }
    return count;
}

int PackageManager::ListInstalled(Package** results, int max_results) {
    LazyRepo();
    int count = 0;
    for (int i = 0; i < package_count && count < max_results; i++) {
        if (packages[i].state == PKG_INSTALLED) results[count++] = &packages[i];
    }
    return count;
}

int PackageManager::ListAll(Package** results, int max_results) {
    LazyRepo();
    int count = 0;
    for (int i = 0; i < package_count && count < max_results; i++) {
        results[count++] = &packages[i];
    }
    return count;
}

Package* PackageManager::GetPackages() { LazyRepo(); return packages; }
int PackageManager::GetPackageCount() { LazyRepo(); return package_count; }
const char* PackageManager::GetRepositoryHost() { return PKG_REPOSITORY_HOST; }
const char* PackageManager::GetLastSyncMessage() { return pkg_last_sync_message; }
bool PackageManager::LastSyncSucceeded() { return pkg_last_sync_ok; }
int PackageManager::GetPendingUpdateCount() {
    LazyRepo();
    int pending = KpkgRepo::PendingUpdates();
    for (int i = 0; i < package_count; i++) {
        if (!packages[i].v3 && packages[i].state == PKG_INSTALLED &&
            packages[i].latest_version[0] &&
            !peq(packages[i].version, packages[i].latest_version)) {
            pending++;
        }
    }
    return pending;
}

void PackageManager::RegisterCommands(void* shell_ptr) {
    KuronoShell* sh = (KuronoShell*)shell_ptr;
    sh->RegisterCommand("kpkg",    "Package manager",    ENV_KURONO, "package", reinterpret_cast<ShellCmdHandler>(cmd_install));
    sh->RegisterCommand("install", "Install package",    ENV_KURONO, "package", reinterpret_cast<ShellCmdHandler>(cmd_install));
    sh->RegisterCommand("remove",  "Remove package",     ENV_KURONO, "package", reinterpret_cast<ShellCmdHandler>(cmd_remove));
    sh->RegisterCommand("update",  "Update packages",    ENV_KURONO, "package", reinterpret_cast<ShellCmdHandler>(cmd_update));
    sh->RegisterCommand("search",  "Search packages",    ENV_KURONO, "package", reinterpret_cast<ShellCmdHandler>(cmd_search));
    sh->RegisterCommand("list",    "List packages",      ENV_KURONO, "package", reinterpret_cast<ShellCmdHandler>(cmd_list));
    sh->RegisterCommand("pkginfo", "Package info",       ENV_KURONO, "package", reinterpret_cast<ShellCmdHandler>(cmd_info));
}

int PackageManager::cmd_install(void* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return pa(out, 0, mx, "Usage: install <package>\n");

    // background install: `kpkg install --daemon <pkg>` (or --bg) hands the download and
    // extract to kpkg-daemon's worker and returns at once so a gui install never blocks the
    // desktop. the foreground form runs inline for the cli, where blocking is expected.
    {
        bool bg = false;
        const char* bg_name = nullptr;
        for (int i = 1; i < argc; i++) {
            if (peq(argv[i], "--daemon") || peq(argv[i], "--bg")) { bg = true; continue; }
            // first non-flag, non-subcommand token after argv0 is the package.
            if (!bg_name && !peq(argv[i], "install") && !peq(argv[i], "kpkg") &&
                argv[i][0] != '-') bg_name = argv[i];
        }
        if (bg) {
            int p = 0;
            if (!bg_name) return pa(out, 0, mx, "Usage: kpkg install --daemon <package>\n");
            if (KpkgDaemon::RequestInstall(bg_name)) {
                p = pa(out, p, mx, "Queued '");
                p = pa(out, p, mx, bg_name);
                p = pa(out, p, mx, "' for background install via kpkg-daemon.\n");
                p = pa(out, p, mx, "The desktop stays responsive; watch progress with: kpkg-daemon status\n");
            } else {
                p = pa(out, p, mx, "kpkg-daemon is busy with another install; try again shortly.\n");
            }
            return p;
        }
    }

    // --force / -f: replace a built in copy or reinstall (kpkg install --force git)
    bool force = false;
    const char* fargv[24];
    {
        int fc = 0;
        for (int i = 0; i < argc && fc < 24; i++) {
            if (i > 0 && (peq(argv[i], "--force") || peq(argv[i], "-f"))) { force = true; continue; }
            fargv[fc++] = argv[i];
        }
        argc = fc;
        argv = fargv;
        if (argc < 2) return pa(out, 0, mx, "Usage: install <package>   (kpkg help for the rest)\n");
    }

    // kpkg <subcommand>: the package manager's own verbs. claude keeps its old handling below.
    if (peq(argv[0], "kpkg")) {
        const char* sub = argv[1];
        bool is_claude = argc >= 3 && (peq(argv[2], "claude") || peq(argv[2], "opencode"));   // handled below
        if (peq(sub, "help") || peq(sub, "--help") || peq(sub, "-h")) {
            int p = 0;
            p = pa(out, p, mx, "kpkg - Kurono package manager (signed repository kurono.satorut.com)\n"
                               "  kpkg sync                 fetch and verify the package index\n"
                               "  kpkg list [--all]         installed packages (--all: the whole repository)\n"
                               "  kpkg search <text>        search names and descriptions\n"
                               "  kpkg info <package>       version, size, license, dependencies, source\n"
                               "  kpkg install [--force] <package>   install with dependencies (resumes after an interruption)\n"
                               "  kpkg remove [--force] <package>    remove what the package installed\n"
                               "  kpkg update [<package>]   update one package, or every installed one\n");
            return p;
        }
        // a lookup is a lookup for claude too, so `kpkg info claude` only shows it.
        bool lookup = peq(sub, "list") || peq(sub, "ls") || peq(sub, "search") || peq(sub, "info") || peq(sub, "show");
        if (!is_claude || lookup) {
            if (peq(sub, "list") || peq(sub, "ls")) return cmd_list(sh, argc - 1, argv + 1, out, mx);
            if (peq(sub, "search")) return cmd_search(sh, argc - 1, argv + 1, out, mx);
            if (peq(sub, "info") || peq(sub, "show")) return cmd_info(sh, argc - 1, argv + 1, out, mx);
            if (peq(sub, "remove") || peq(sub, "uninstall") || peq(sub, "rm")) {
                const char* rv[4] = { "remove", argc >= 3 ? argv[2] : nullptr, force ? "--force" : nullptr, nullptr };
                return cmd_remove(sh, argc >= 3 ? (force ? 3 : 2) : 1, rv, out, mx);
            }
            if (peq(sub, "update") || peq(sub, "upgrade")) return cmd_update(sh, argc - 1, argv + 1, out, mx);
        }
    }

    if (peq(argv[0], "kpkg") && argc >= 2 && peq(argv[1], "sync")) {
        int p = 0;
        p = pa(out, p, mx, "Syncing repository from ");
        p = pa(out, p, mx, PKG_REPOSITORY_HOST);
        p = pa(out, p, mx, "...\n");
        if (!SyncRepository()) {
            p = pa(out, p, mx, "✗ ");
            p = pa(out, p, mx, GetLastSyncMessage());
            p = pac(out, p, mx, '\n');
            return p;
        }
        p = pa(out, p, mx, "✓ ");
        p = pa(out, p, mx, GetLastSyncMessage());
        p = pac(out, p, mx, '\n');
        return p;
    }

    // kpkg setup <target>  -> hand off to gpu driver installer
    if (peq(argv[0], "kpkg") && argc >= 2 && peq(argv[1], "setup")) {
        return GpuDriverInstaller::CmdSetup(argc, argv, out, mx);
    }

    const char* name = argv[1];
    if (peq(argv[0], "kpkg") && argc >= 3) name = argv[2];

    // claude code: anthropic's own release over https (kfetch), never from a
    // kurono server. `kpkg update claude` only acts on an installed copy.
    if (peq(name, "opencode")) {
        const bool kp = peq(argv[0], "kpkg");
        const bool upd = kp && argc >= 3 && (peq(argv[1], "update") || peq(argv[1], "upgrade"));
        const bool rem = kp && argc >= 3 && (peq(argv[1], "remove") || peq(argv[1], "uninstall") || peq(argv[1], "rm"));
        const char* chan = "latest";
        const int ci = kp ? 3 : 2;
        if (argc > ci && argv[ci][0] != '-') chan = argv[ci];
        bool ok;
        if (rem) ok = RemoveOpenCode();
        else if (upd && !OpenCodeHost::Installed()) { pset_sync_message("OpenCode is not installed; run: kpkg install opencode"); ok = false; }
        else ok = InstallOpenCode(chan);
        SerialLogger::Log(ok ? "[kpkg] opencode: done: " : "[kpkg] opencode: FAILED: ");
        SerialLogger::Log(GetLastSyncMessage());
        SerialLogger::Log("\r\n");
        int p = pa(out, 0, mx, ok ? "\xE2\x9C\x93 " : "\xE2\x9C\x97 ");
        p = pa(out, p, mx, GetLastSyncMessage());
        p = pac(out, p, mx, '\n');
        if (ok && !rem) p = pa(out, p, mx, "  start it with: opencode\n  Log in yourself; kpkg never reads or stores your credentials.\n");
        KuronoShell::EmitIncrementalRange(out, 0, p);   // text after a streamed line is dropped otherwise
        return p;
    }

    if (peq(name, "claude")) {
        bool kp = peq(argv[0], "kpkg");
        bool upd = kp && argc >= 3 && (peq(argv[1], "update") || peq(argv[1], "upgrade"));
        bool rem = kp && argc >= 3 && (peq(argv[1], "remove") || peq(argv[1], "uninstall"));
        const char* chan = "latest";
        int ci = kp ? 3 : 2;
        if (argc > ci && argv[ci][0] != '-') chan = argv[ci];
        int p = 0;
        if (rem) {
            if (RemoveClaude()) return pa(out, 0, mx, "\xE2\x9C\x93 Claude Code removed.\n");
            p = pa(out, 0, mx, "\xE2\x9C\x97 ");
            p = pa(out, p, mx, GetLastSyncMessage());
            return pac(out, p, mx, '\n');
        }
        p = pa(out, p, mx, upd ? "Updating Claude Code from Anthropic's release storage (downloads.claude.ai)\n"
                               : "Installing Claude Code from Anthropic's release storage (downloads.claude.ai)\n");
        KuronoShell::EmitIncrementalRange(out, 0, p);
        bool ok = InstallClaude(chan, upd);
        SerialLogger::Log(ok ? "[kpkg] claude: done: " : "[kpkg] claude: FAILED: ");
        SerialLogger::Log(GetLastSyncMessage());
        SerialLogger::Log("\r\n");
        Package* cp = Find("claude");
        p = 0;
        if (ok && !g_cl_changed) {
            // already current: the stream above said so, nothing more to print
        } else if (ok) {
            p = pa(out, p, mx, "\xE2\x9C\x93 ");
            p = pa(out, p, mx, GetLastSyncMessage());
            p = pa(out, p, mx, "\n  Claude Code ");
            if (cp) p = pa(out, p, mx, cp->version);
            p = pa(out, p, mx, " is ready: run  claude --version  or  claude\n");
            p = pa(out, p, mx, "  Log in yourself on first run; kpkg never reads or stores your credentials.\n");
        } else {
            p = pa(out, p, mx, "\xE2\x9C\x97 ");
            p = pa(out, p, mx, GetLastSyncMessage());
            p = pac(out, p, mx, '\n');
        }
        // the terminal drops the returned text once anything was streamed, so the
        // closing message goes through the stream too.
        KuronoShell::EmitIncrementalRange(out, 0, p);
        return p;
    }

    if (pends_with(name, ".kro") && KVFS::Exists(name)) {
        char app_name[PKG_MAX_NAME];
        PathBuf entry_path;
        if (!entry_path.ok()) return pa(out, 0, mx, "Not enough memory.\n");
        int p = 0;
        p = pa(out, p, mx, "Installing local .kro app from ");
        p = pa(out, p, mx, name);
        p = pa(out, p, mx, "...\n");
        if (InstallKro(name, app_name, (int)sizeof(app_name), entry_path, KVFS_MAX_PATH)) {
            Package* pkg = Find(app_name);
            p = pa(out, p, mx, "OK installed ");
            p = pa(out, p, mx, app_name);
            if (pkg && pkg->version[0]) {
                p = pa(out, p, mx, " ");
                p = pa(out, p, mx, pkg->version);
            }
            p = pa(out, p, mx, " into /apps/\n");
            p = pa(out, p, mx, "Entry: ");
            p = pa(out, p, mx, entry_path);
            p = pac(out, p, mx, '\n');
        } else {
            p = pa(out, p, mx, "ERROR ");
            p = pa(out, p, mx, GetLastSyncMessage());
            p = pac(out, p, mx, '\n');
        }
        return p;
    }

    // kpkg install debian  -> download large rootfs from server,
    // stage it to disk, write pending-update marker, prompt reboot.
    if (peq(name, "debian")) {
        int p = 0;
        // resolve the rootfs url and size from the published manifest rather than a hardcoded
        // path; the artifact lives under /packages/debian/ per manifest.json.
        Package* dpkg = Find("debian");
        if (!dpkg && SyncRepository()) dpkg = Find("debian");
        if (!dpkg) {
            return pa(out, p, mx, "\xE2\x9C\x97 'debian' is not in the repository index.\n");
        }
        if (!pfetch_manifest(dpkg)) {
            p = pa(out, p, mx, "\xE2\x9C\x97 ");
            p = pa(out, p, mx, GetLastSyncMessage());
            return pac(out, p, mx, '\n');
        }
        char dpath[200];
        purl_path(dpkg->download_url, dpath, sizeof(dpath));
        if (!dpath[0]) {
            return pa(out, p, mx, "\xE2\x9C\x97 Debian manifest carries no download url.\n");
        }
        // the single-shot path buffers the whole image in ram, and the full rootfs needs a
        // streaming download plus persistent storage (this build boots from CD with a ram-backed
        // fs). fail clearly instead of silently truncating or timing out at the 20 s recv cap.
        unsigned int rootfs_kb = dpkg->size;  // manifest size, already in KB
        if (rootfs_kb > (unsigned int)(PKG_HTTP_BUFFER_MAX / 1024)) {
            p = pa(out, p, mx, "\xE2\x9C\x97 Debian rootfs is ");
            p = pai(out, p, mx, rootfs_kb / 1024u);
            p = pa(out, p, mx, " MB \xE2\x80\x94 larger than the ");
            p = pai(out, p, mx, (unsigned int)(PKG_HTTP_BUFFER_MAX / (1024 * 1024)));
            p = pa(out, p, mx, " MB single-shot download path.\n");
            p = pa(out, p, mx, "  A streaming download + a persistent disk are required first\n");
            p = pa(out, p, mx, "  (see HANDOFF). To run Debian now, rebuild with ");
            p = pa(out, p, mx, "\033[36mEMBED_DEBIAN=1\033[0m\n");
            p = pa(out, p, mx, "  to bake the rootfs into the kernel image.\n");
            return p;
        }
        p = pa(out, p, mx, "Downloading Debian rootfs from ");
        p = pa(out, p, mx, PKG_REPOSITORY_HOST);
        p = pa(out, p, mx, " (this may take several minutes)...\n");

        char* payload = (char*)KernelHeap::Alloc(PKG_HTTP_BUFFER_MAX + 1);
        if (!payload) {
            return pa(out, p, mx, "\xE2\x9C\x97 Not enough heap to buffer the download.\n");
        }
        int status = 0, payload_len = 0;
        bool ok = phttp_get(PKG_REPOSITORY_HOST, dpath,
                              payload, PKG_HTTP_BUFFER_MAX + 1, &status, &payload_len);
        if (!ok || status != 200 || payload_len <= 0) {
            KernelHeap::Free(payload);
            p = pa(out, p, mx, "\xE2\x9C\x97 Server fetch failed: ");
            p = pa(out, p, mx, GetLastSyncMessage());
            return pac(out, p, mx, '\n');
        }
        if (!DebianRootfs::SaveDownloaded((const uint8_t*)payload, (uint32_t)payload_len)) {
            KernelHeap::Free(payload);
            return pa(out, p, mx, "\xE2\x9C\x97 Could not write Debian rootfs to disk.\n");
        }
        KernelHeap::Free(payload);

        // optional gpu hint: kpkg install debian nvidia | amd | auto | none
        const char* gpu_hint = "none";
        if (peq(argv[0], "kpkg") && argc >= 4) gpu_hint = argv[3];
        else if (!peq(argv[0], "kpkg") && argc >= 3) gpu_hint = argv[2];

        SystemUpdate::QueueUpdate("debian-install", gpu_hint);

        p = pa(out, p, mx, "\xE2\x9C\x93 Debian rootfs downloaded (");
        char szbuf[16]; int sp = 0;
        unsigned int mbsize = (unsigned int)(payload_len / (1024 * 1024));
        if (mbsize == 0) mbsize = 1;
        char tmp[12]; int ti = 0;
        if (mbsize == 0) tmp[ti++] = '0';
        else { unsigned int v = mbsize; char rev[12]; int ri = 0; while (v) { rev[ri++] = '0' + (v % 10); v /= 10; } while (ri) tmp[ti++] = rev[--ri]; }
        tmp[ti] = 0;
        sp = 0; for (int i = 0; tmp[i]; i++) szbuf[sp++] = tmp[i]; szbuf[sp] = 0;
        p = pa(out, p, mx, szbuf);
        p = pa(out, p, mx, " MB) and staged.\n");
        p = pa(out, p, mx, "  GPU hint: ");
        p = pa(out, p, mx, gpu_hint);
        p = pa(out, p, mx, "\n");
        p = pa(out, p, mx, "\n\033[33m\xE2\x9A\xA0  A reboot is required to finish setup.\033[0m\n");
        p = pa(out, p, mx, "  Run \033[36mreboot\033[0m now \xE2\x80\x94 the system update screen will:\n");
        p = pa(out, p, mx, "    \xE2\x80\xA2 verify the rootfs\n");
        p = pa(out, p, mx, "    \xE2\x80\xA2 boot Debian and run apt-get update\n");
        if (!peq(gpu_hint, "none")) {
            p = pa(out, p, mx, "    \xE2\x80\xA2 install GPU drivers (");
            p = pa(out, p, mx, gpu_hint);
            p = pa(out, p, mx, ") inside Debian\n");
        }
        p = pa(out, p, mx, "    \xE2\x80\xA2 then continue to the desktop.\n");
        return p;
    }

    // firefox / firefox-esr: real cross-compiled Firefox 140.11.0esr (musl PIE,
    // 174 mb libxul, ~235 mb closure). it ships as one big tar that's far past
    // the generic 16 mb single-shot installer, so it gets a dedicated streaming
    // download+extract straight into /apps/firefox/, then the launcher symlinks
    // + deps manifest are wired.
    if (peq(name, "firefox") || peq(name, "firefox-esr")) name = "firefox";
    if (peq(name, "firefox") && g_kpkg_allow_legacy) {      // the old plain-http stream, test rigs only
        int p = 0;
        p = pa(out, p, mx, "Installing Firefox 140.11.0esr from ");
        p = pa(out, p, mx, FF_ORIGIN_HOST);
        p = pa(out, p, mx, "\n(~275 MB download - this takes a while)...\n");
        // stream to terminal now so the user sees we started before the long
        // blocking download.
        KuronoShell::EmitIncrementalRange(out, 0, p);

        if (!ff_stream_install()) {
            int q = 0;
            q = pa(out, q, mx, "\xE2\x9C\x97 Firefox install failed: ");
            q = pa(out, q, mx, GetLastSyncMessage());
            q = pac(out, q, mx, '\n');
            return q;
        }

        ff_finalize_install();

        Package* pkg = FindOrCreate("firefox");
        if (pkg) {
            pcpy(pkg->version, "140.11.0esr", (int)sizeof(pkg->version));
            pcpy(pkg->latest_version, "140.11.0esr", (int)sizeof(pkg->latest_version));
            pcpy(pkg->description, "Firefox 140.11.0esr (musl/Wayland)", PKG_MAX_DESC);
            pcpy(pkg->category, "apps", (int)sizeof(pkg->category));
            pkg->state = PKG_INSTALLED;
            pregister_installed(pkg);
        }

        p = 0;
        p = pa(out, p, mx, "\xE2\x9C\x93 Firefox installed into /apps/firefox.\n");
        p = pa(out, p, mx, "  Entry: /apps/firefox/firefox  (interp ld-musl, libs in /apps/firefox/lib)\n");
        p = pa(out, p, mx, "  Launch it from the desktop or run: firefox\n");
        return p;
    }

    int p = 0;
    p = pa(out, p, mx, "Installing ");
    p = pa(out, p, mx, name);
    p = pa(out, p, mx, " from ");
    p = pa(out, p, mx, PKG_REPOSITORY_HOST);
    p = pa(out, p, mx, "...\n");
    KuronoShell::EmitIncrementalRange(out, 0, p);

    bool ok = InstallForce(name, force);
    p = 0;
    if (!LastMessageShown()) {          // the v3 installer already printed its own last line
        p = pa(out, p, mx, ok ? "OK: " : "ERROR: ");
        p = pa(out, p, mx, GetLastSyncMessage());
        p = pac(out, p, mx, '\n');
    }
    KuronoShell::EmitIncrementalRange(out, 0, p);   // streamed text hides the return value
    return p;
}

int PackageManager::cmd_remove(void* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    bool force = false;
    const char* name = nullptr;
    for (int i = 1; i < argc; i++) {
        if (!argv[i]) continue;
        if (peq(argv[i], "--force") || peq(argv[i], "-f")) force = true;
        else if (!name) name = argv[i];
    }
    if (!name) return pa(out, 0, mx, "Usage: remove [--force] <package>\n");

    int p = 0;
    if (RemoveForce(name, force)) {
        p = pa(out, p, mx, "OK: ");
        p = pa(out, p, mx, name);
        p = pa(out, p, mx, " removed.\n");
    } else {
        p = pa(out, p, mx, "ERROR: ");
        p = pa(out, p, mx, GetLastSyncMessage());
        p = pac(out, p, mx, '\n');
    }
    return p;
}

int PackageManager::cmd_update(void* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    int p = 0;
    // claude code updates straight from anthropic, not from the kurono repo, so
    // it must not wait for (or fail with) the repository sync below.
    if (argc >= 2 && peq(argv[1], "claude")) {
        p = pa(out, p, mx, "Updating Claude Code from Anthropic's release storage (downloads.claude.ai)\n");
        KuronoShell::EmitIncrementalRange(out, 0, p);
        bool ok = InstallClaude(argc >= 3 ? argv[2] : "latest", true);
        p = 0;
        if (!ok || g_cl_changed) {
            p = pa(out, 0, mx, ok ? "\xE2\x9C\x93 " : "\xE2\x9C\x97 ");
            p = pa(out, p, mx, GetLastSyncMessage());
            p = pac(out, p, mx, '\n');
        }
        KuronoShell::EmitIncrementalRange(out, 0, p);   // see cmd_install: streamed text hides the return
        return p;
    }
    p = pa(out, p, mx, "Syncing repository from ");
    p = pa(out, p, mx, PKG_REPOSITORY_HOST);
    p = pa(out, p, mx, "...\n");
    if (!SyncRepository()) {
        p = pa(out, p, mx, "✗ ");
        p = pa(out, p, mx, GetLastSyncMessage());
        p = pac(out, p, mx, '\n');
        return p;
    }
    p = pa(out, p, mx, "✓ ");
    p = pa(out, p, mx, GetLastSyncMessage());
    p = pac(out, p, mx, '\n');

    KuronoShell::EmitIncrementalRange(out, 0, p);   // the update lines below stream; so must these
    p = 0;
    if (argc >= 2) {
        bool ok1 = Update(argv[1]);
        if (!LastMessageShown()) {
            p = pa(out, p, mx, ok1 ? "OK: " : "ERROR: ");
            p = pa(out, p, mx, GetLastSyncMessage());
            p = pac(out, p, mx, '\n');
        }
        KuronoShell::EmitIncrementalRange(out, 0, p);
        return p;
    }

    int pending = GetPendingUpdateCount();
    if (pending == 0) {
        p = pa(out, p, mx, "\xE2\x9C\x93 All installed packages are already current.\n");
        KuronoShell::EmitIncrementalRange(out, 0, p);
        return p;
    }

    if (UpdateAll()) {
        p = pa(out, p, mx, "\xE2\x9C\x93 Updated ");
        p = pai(out, p, mx, (unsigned int)pending);
        p = pa(out, p, mx, " package(s).\n");
    } else {
        p = pa(out, p, mx, "\xE2\x9C\x97 ");
        p = pa(out, p, mx, GetLastSyncMessage());
        p = pac(out, p, mx, '\n');
    }
    KuronoShell::EmitIncrementalRange(out, 0, p);
    return p;
}

int PackageManager::cmd_search(void* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return pa(out, 0, mx, "Usage: search <term>\n");
    LazyRepo();

    RefreshClaudeState();
    Package* results[32];
    int count = Search(argv[1], results, 32);

    int p = 0;
    if (count == 0) {
        p = pa(out, p, mx, "No packages found matching '");
        p = pa(out, p, mx, argv[1]);
        p = pa(out, p, mx, "'\n");
    } else {
        for (int i = 0; i < count; i++) {
            const Package* r = results[i];
            bool in = r->state == PKG_INSTALLED;
            p = Cli::Put(out, p, mx, "  ");
            p = Cli::Dot(out, p, mx, in ? Cli::GOOD : Cli::OFF);
            p = Cli::Put(out, p, mx, " ");
            p = Cli::Col(out, p, mx, r->name, 22);
            p = Cli::Col(out, p, mx, r->latest_version[0] ? r->latest_version : r->version, 16);
            p = Cli::Dim(out, p, mx, r->description);
            p = pac(out, p, mx, '\n');
        }
    }
    return p;
}

int PackageManager::cmd_list(void* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    bool installed_only = true;
    if (argc >= 2 && peq(argv[1], "--all")) installed_only = false;
    LazyRepo();
    RefreshClaudeState();

    int p = 0;
    int have = 0, shown = 0;
    for (int i = 0; i < package_count; i++) if (packages[i].state == PKG_INSTALLED) have++;
    p = Cli::Title(out, p, mx, "Packages", installed_only ? "installed" : "everything in the store");

    for (int i = 0; i < package_count; i++) {
        const Package& k = packages[i];
        bool in = k.state == PKG_INSTALLED;
        if (installed_only && !in) continue;
        shown++;

        p = Cli::Put(out, p, mx, "  ");
        p = Cli::Dot(out, p, mx, in ? Cli::GOOD : Cli::OFF);
        p = Cli::Put(out, p, mx, " ");
        p = Cli::Col(out, p, mx, k.name, 22);
        bool newer = k.latest_version[0] && !peq(k.version, k.latest_version);
        if (newer) {
            p = Cli::Put(out, p, mx, k.version);
            p = Cli::Code(out, p, mx, "\033[33m");
            p = Cli::Put(out, p, mx, " > ");
            p = Cli::Put(out, p, mx, k.latest_version);
            p = Cli::Code(out, p, mx, "\033[0m");
            int w = Cli::Width(k.version) + 3 + Cli::Width(k.latest_version);
            do p = Cli::Put(out, p, mx, " "); while (++w < 16);
        } else {
            p = Cli::Col(out, p, mx, k.version, 16);
        }
        p = Cli::Code(out, p, mx, "\033[90m");
        p = Cli::Col(out, p, mx, k.category, 14);
        p = Cli::SizeKb(out, p, mx, k.size);
        p = Cli::Code(out, p, mx, "\033[0m");
        p = Cli::Put(out, p, mx, "\n");
    }
    if (shown) p = Cli::Put(out, p, mx, "\n");
    p = Cli::Put(out, p, mx, "  ");
    p = Cli::Num(out, p, mx, have);
    p = Cli::Put(out, p, mx, " installed");
    if (!installed_only) {
        p = Cli::Put(out, p, mx, ", ");
        p = Cli::Num(out, p, mx, package_count - have);
        p = Cli::Put(out, p, mx, " available");
    }
    p = Cli::Put(out, p, mx, "\n\n");
    return p;
}

int PackageManager::cmd_info(void* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return pa(out, 0, mx, "Usage: pkginfo <package>\n");

    LazyRepo();
    if (peq(argv[1], "claude")) RefreshClaudeState();
    if (peq(argv[1], "opencode")) RefreshOpenCodeState();
    Package* pkg = Find(argv[1]);
    if (!pkg) return pa(out, 0, mx, "Package not found\n");

    int p = 0;
    Cli::Tone tone = Cli::OFF;
    const char* word = "not installed";
    if (pkg->state == PKG_INSTALLED)     { tone = Cli::GOOD; word = "installed"; }
    else if (pkg->state == PKG_UPDATING) { tone = Cli::WARN; word = "updating"; }
    else if (pkg->state == PKG_BROKEN)   { tone = Cli::BAD;  word = "broken"; }
    p = Cli::TitleState(out, p, mx, pkg->name, tone, word);
    if (pkg->description[0]) {
        p = Cli::Put(out, p, mx, "  ");
        p = Cli::Put(out, p, mx, pkg->description);
        p = Cli::Put(out, p, mx, "\n\n");
    }
    p = Cli::Row(out, p, mx, "version", pkg->version);
    if (pkg->latest_version[0] && !peq(pkg->version, pkg->latest_version))
        p = Cli::RowState(out, p, mx, "newest", Cli::WARN, pkg->latest_version);
    p = Cli::Row(out, p, mx, "category", pkg->category);
    p = Cli::Key(out, p, mx, "size");
    p = Cli::SizeKb(out, p, mx, pkg->size);
    p = pac(out, p, mx, '\n');
    if (pkg->v3) {
        p = Cli::Key(out, p, mx, "download");
        p = Cli::SizeKb(out, p, mx, (long long)(pkg->size_bytes >> 10));
        p = pac(out, p, mx, '\n');
    }
    if (pkg->v3 && pkg->license[0]) p = Cli::Row(out, p, mx, "license", pkg->license);
    if (pkg->v3 && pkg->source[0])  p = Cli::Row(out, p, mx, "source", pkg->source);
    if (pkg->v3 && pkg->dep_count) {
        p = Cli::Key(out, p, mx, "needs");
        for (int i = 0; i < pkg->dep_count; i++) { if (i) p = pa(out, p, mx, ", "); p = pa(out, p, mx, pkg->deps[i]); }
        p = pac(out, p, mx, '\n');
    }
    if (pkg->repo_path[0]) p = Cli::Row(out, p, mx, "repo path", pkg->repo_path);
    if (pkg->v3 && pkg->builtin) {
        p = pac(out, p, mx, '\n');
        p = Cli::Note(out, p, mx, "part of this system, not installed by kpkg (install --force replaces it)");
    }
    p = pac(out, p, mx, '\n');
    return p;
}

Package* PackageManager::GetPackage(int idx) {
    if (idx < 0 || idx >= package_count) return nullptr;
    return &packages[idx];
}

int PackageManager::InstalledCount() {
    int n = 0;
    for (int i = 0; i < package_count; i++) {
        if (packages[i].state == PKG_INSTALLED) n++;
    }
    return n;
}

int PackageManager::AvailableCount() {
    int n = 0;
    for (int i = 0; i < package_count; i++) {
        if (packages[i].state != PKG_INSTALLED) n++;
    }
    return n;
}
