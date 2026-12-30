#include "windows_cmds.h"
#include "../fs/pathbuf.h"
#include "../fs/kvfs.h"
#include "../fs/vfs_walk.h"   // mount-aware walks/grep for the caller migration
#include "../kernel/time.h"
#include "../kernel/heap.h"
#include "../proc/scheduler.h"
#include "../proc/smp.h"          // cpu count
#include "../kernel/pmm.h"        // real ram
#include "../linux/kls.h"         // hostname
#include "../net/tcpip.h"         // real addresses
#include "linux_cmds.h"           // taskkill shares kill

//  windows bridge - nt-style commands for kurono shell

static bool _weq(const char* a, const char* b) {
    while (*a && *b) { if (*a != *b) return false; a++; b++; } return *a==*b;
}
static int _wa(char* b, int p, int m, const char* s) {
    while (*s && p<m-1) b[p++]=*s++; b[p]=0; return p;
}
static int _wac(char* b, int p, int m, char c) { if (p<m-1) {b[p++]=c; b[p]=0;} return p; }
static int _wai(char* b, int p, int m, int v) {
    if (v<0) { p=_wac(b,p,m,'-'); v=-v; }
    if (v==0) return _wac(b,p,m,'0');
    char t[12]; int ti=0;
    while (v>0) { t[ti++]='0'+(v%10); v/=10; }
    while (ti>0) p=_wac(b,p,m,t[--ti]);
    return p;
}
static int _wau(char* b, int p, int m, unsigned int v) {
    if (v==0) return _wac(b,p,m,'0');
    char t[12]; int ti=0;
    while (v>0) { t[ti++]='0'+(v%10); v/=10; }
    while (ti>0) p=_wac(b,p,m,t[--ti]);
    return p;
}

// right-aligned number
static int _war(char* b, int p, int m, unsigned long long v, int w) {
    char t[24]; int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (int i = n; i < w; i++) p = _wac(b, p, m, ' ');
    while (n > 0) p = _wac(b, p, m, t[--n]);
    return p;
}
static int _wa2(char* b, int p, int m, int v) { p = _wac(b, p, m, (char)('0' + v / 10 % 10)); return _wac(b, p, m, (char)('0' + v % 10)); }
// the local time from unix seconds, shown as YYYY-MM-DD, two spaces, then HH:MM.
static int _wdate(char* b, int p, int m, uint64_t utc) {
    int64_t t = TimeManager::ToLocal((int64_t)utc);
    if (t < 0) t = 0;
    int64_t days = t / 86400, sec = t % 86400;
    int64_t z = days + 719468, era = z / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153, d = doy - (153 * mp + 2) / 5 + 1, mo = mp < 10 ? mp + 3 : mp - 9;
    int64_t y = yoe + era * 400 + (mo <= 2 ? 1 : 0);
    p = _wai(b, p, m, (int)y); p = _wac(b, p, m, '-'); p = _wa2(b, p, m, (int)mo); p = _wac(b, p, m, '-'); p = _wa2(b, p, m, (int)d);
    p = _wa(b, p, m, "  "); p = _wa2(b, p, m, (int)(sec / 3600)); p = _wac(b, p, m, ':');
    return _wa2(b, p, m, (int)(sec / 60 % 60));
}
static int _wfail(char* out, int mx, const char* why) { KuronoShell::SetExitStatus(1); return _wa(out, 0, mx, why); }

static int _print_tree(KVFSNode* node, char* out, int p, int mx, int depth) {
    for (int i = 0; i < node->child_count && p < mx - 100; i++) {
        KVFSNode* c = node->children[i];
        if (!c) continue;

        for (int d = 0; d < depth; d++) {
            if (d == depth - 1)
                p = _wa(out, p, mx, (i == node->child_count - 1) ? "└── " : "├── ");
            else
                p = _wa(out, p, mx, "│   ");
        }
        p = _wa(out, p, mx, c->name);
        p = _wac(out, p, mx, '\n');

        if (c->type == KVFS_DIR && depth < 6) {
            p = _print_tree(c, out, p, mx, depth + 1);
        }
    }
    return p;
}

void WindowsCmds::RegisterAll(KuronoShell* sh) {
    using namespace WindowsCmds;
    sh->RegisterCommand("dir",        "List directory (DOS)",     ENV_WINDOWS, "filesystem", cmd_dir);
    sh->RegisterCommand("copy",       "Copy files",              ENV_WINDOWS, "filesystem", cmd_copy);
    sh->RegisterCommand("move",       "Move files",              ENV_WINDOWS, "filesystem", cmd_move);
    sh->RegisterCommand("del",        "Delete files",            ENV_WINDOWS, "filesystem", cmd_del);
    sh->RegisterCommand("type",       "Display file contents",   ENV_WINDOWS, "filesystem", cmd_type);
    sh->RegisterCommand("md",         "Make directory",          ENV_WINDOWS, "filesystem", cmd_md);
    sh->RegisterCommand("rd",         "Remove directory",        ENV_WINDOWS, "filesystem", cmd_rd);
    sh->RegisterCommand("ren",        "Rename file",             ENV_WINDOWS, "filesystem", cmd_ren);
    sh->RegisterCommand("cls",        "Clear screen",            ENV_WINDOWS, "builtin",    cmd_cls);
    sh->RegisterCommand("findstr",    "Search text",             ENV_WINDOWS, "text",       cmd_findstr);
    sh->RegisterCommand("tasklist",   "List processes",          ENV_WINDOWS, "system",     cmd_tasklist);
    sh->RegisterCommand("taskkill",   "Kill process",            ENV_WINDOWS, "system",     cmd_taskkill);
    sh->RegisterCommand("systeminfo", "System information",      ENV_WINDOWS, "system",     cmd_systeminfo);
    sh->RegisterCommand("ipconfig",   "Network information",     ENV_WINDOWS, "network",    cmd_ipconfig);
    sh->RegisterCommand("ver",        "Windows version",         ENV_WINDOWS, "system",     cmd_ver);
    sh->RegisterCommand("tree",       "Directory tree",          ENV_WINDOWS, "filesystem", cmd_tree);
    sh->RegisterCommand("attrib",     "File attributes",         ENV_WINDOWS, "filesystem", cmd_attrib);
    sh->RegisterCommand("chkdsk",     "Check disk",              ENV_WINDOWS, "system",     cmd_chkdsk);
}

//  windows command implementations

int WindowsCmds::cmd_dir(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    const char* path = (argc > 1) ? argv[1] : ".";
    KVFSStatInfo dst;
    if (KVFS::StatInfo(path, &dst, false) != KVFS_OK ||
        (dst.type != KVFS_DIR && dst.type != KVFS_MOUNTPOINT))
        return _wfail(out, mx, "The system cannot find the path specified.\n");

    int p = 0;
    p = _wa(out, p, mx, " Directory of ");
    p = _wa(out, p, mx, (path[0] == '.' && !path[1]) ? KVFS::GetCwd() : path);
    p = _wa(out, p, mx, "\n\n");

    int file_count = 0, dir_count = 0;
    unsigned long long total_size = 0;

    int start = 0;
    for (;;) {
        KVFSEntry ent[4];
        int next = 0;
        int got = KVFS::ListNode(path, start, ent, 4, &next, nullptr, nullptr);
        if (got <= 0) break;
        for (int i = 0; i < got; i++) {
            bool isdir = (ent[i].type == KVFS_DIR || ent[i].type == KVFS_MOUNTPOINT);
            PathBuf cpath;
            VfsWalk::JoinPath(cpath, KVFS_MAX_PATH, path, ent[i].name);
            KVFSStatInfo cs;
            bool have = KVFS::StatInfo(cpath, &cs, true) == KVFS_OK;
            unsigned long long csize = have && !isdir ? cs.size : 0;
            p = have ? _wdate(out, p, mx, cs.mtime) : _wa(out, p, mx, "                 ");
            p = _wac(out, p, mx, ' ');

            if (isdir) {
                p = _wa(out, p, mx, "   <DIR>          ");
                dir_count++;
            } else {
                p = _war(out, p, mx, csize, 17);
                p = _wac(out, p, mx, ' ');
                file_count++;
                total_size += csize;
            }
            p = _wa(out, p, mx, ent[i].name);
            p = _wac(out, p, mx, '\n');
        }
        if (next <= start) break;
        start = next;
    }

    p = _wa(out, p, mx, "              ");
    p = _wai(out, p, mx, file_count);
    p = _wa(out, p, mx, " File(s)  ");
    p = _war(out, p, mx, total_size, 0);
    p = _wa(out, p, mx, " bytes\n");
    p = _wa(out, p, mx, "              ");
    p = _wai(out, p, mx, dir_count);
    p = _wa(out, p, mx, " Dir(s)\n");
    return p;
}

int WindowsCmds::cmd_copy(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 3) return _wfail(out, mx, "The syntax of the command is incorrect.\n");
    int err = KVFS::Copy(argv[1], argv[2]);
    if (err != KVFS_OK) return _wfail(out, mx, "The system cannot find the file specified.\n");
    return _wa(out, 0, mx, "        1 file(s) copied.\n");
}

int WindowsCmds::cmd_move(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 3) return _wfail(out, mx, "The syntax of the command is incorrect.\n");
    int err = KVFS::Move(argv[1], argv[2]);
    if (err != KVFS_OK) return _wfail(out, mx, "The system cannot find the file specified.\n");
    return _wa(out, 0, mx, "        1 file(s) moved.\n");
}

int WindowsCmds::cmd_del(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _wfail(out, mx, "The syntax of the command is incorrect.\n");
    int err2 = KVFS::Unlink(argv[1]);
    if (err2 != KVFS_OK) {
        int p = _wfail(out, mx, "Could not delete ");
        p = _wa(out, p, mx, argv[1]);
        return _wac(out, p, mx, '\n');
    }
    return 0;
}

int WindowsCmds::cmd_type(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _wfail(out, mx, "The syntax of the command is incorrect.\n");
    // heap-alloc the read buffer - 64kb on the stack overflows the 64kb kernel stack
    unsigned char* buf = (unsigned char*)KernelHeap::Alloc(KVFS_MAX_CONTENT);
    if (!buf) return _wfail(out, mx, "Not enough memory resources are available.\n");
    int sz = KVFS::ReadFile(argv[1], buf, KVFS_MAX_CONTENT);
    if (sz < 0) {
        KernelHeap::Free(buf);
        return _wfail(out, mx, "The system cannot find the file specified.\n");
    }

    int p = 0;
    for (int i = 0; i < sz && p < mx - 1; i++) out[p++] = (char)buf[i];
    out[p] = 0;
    KernelHeap::Free(buf);
    return p;
}

int WindowsCmds::cmd_md(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _wfail(out, mx, "The syntax of the command is incorrect.\n");
    int err = KVFS::Mkdir(argv[1]);
    if (err != KVFS_OK) return _wfail(out, mx, "A subdirectory or file already exists.\n");
    return 0;
}

int WindowsCmds::cmd_rd(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _wfail(out, mx, "The syntax of the command is incorrect.\n");
    int err = KVFS::Rmdir(argv[1]);
    if (err != KVFS_OK) return _wfail(out, mx, "The directory is not empty.\n");
    return 0;
}

int WindowsCmds::cmd_ren(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 3) return _wfail(out, mx, "The syntax of the command is incorrect.\n");
    int err = KVFS::Move(argv[1], argv[2]);
    if (err != KVFS_OK) return _wfail(out, mx, "The system cannot find the file specified.\n");
    return 0;
}

int WindowsCmds::cmd_cls(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    out[0] = '\x1b'; out[1] = '['; out[2] = 'C'; out[3] = 'L'; out[4] = 'R'; out[5] = 0;
    return 5;
}

int WindowsCmds::cmd_findstr(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 3) return _wa(out, 0, mx, "FINDSTR: Bad command line\n");

    const char* pattern = argv[1];
    int p = 0;
    for (int fi = 2; fi < argc; fi++) {
        char grep_buf[4096];
        int glen = VfsWalk::Grep(argv[fi], pattern, grep_buf, 4096);
        if (glen > 0) {
            p = _wa(out, p, mx, argv[fi]);
            p = _wac(out, p, mx, ':');
            for (int i = 0; i < glen && p < mx - 1; i++)
                out[p++] = grep_buf[i];
            out[p] = 0;
        }
    }
    if (p == 0) p = _wa(out, p, mx, "FINDSTR: No match found\n");
    return p;
}

int WindowsCmds::cmd_tasklist(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    SchedulerProcessSnapshot snaps[64];
    int n = Scheduler::GetProcessSnapshot(snaps, 64);
    int p = _wa(out, 0, mx, "Image Name                     PID    Mem Usage\n");
    for (int i = 0; i < n && p < mx - 100; i++) {
        const SchedulerProcessSnapshot& s = snaps[i];
        if (s.pid == 0 || (s.flags & PROCESS_FLAG_THREAD)) continue;
        int w = p;
        p = _wa(out, p, mx, s.name[0] ? s.name : "process");
        while (p - w < 26) p = _wac(out, p, mx, ' ');
        p = _war(out, p, mx, s.pid, 8);
        p = _war(out, p, mx, s.memory_kb, 11);
        p = _wa(out, p, mx, " K\n");
    }
    return p;
}

int WindowsCmds::cmd_taskkill(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    const char* pid = nullptr;
    bool force = false;
    for (int i = 1; i < argc; i++) {
        if ((_weq(argv[i], "/PID") || _weq(argv[i], "/pid")) && i + 1 < argc) pid = argv[++i];
        else if (_weq(argv[i], "/F") || _weq(argv[i], "/f")) force = true;
        else return _wfail(out, mx, "ERROR: Invalid syntax. Usage: taskkill [/F] /PID <pid>\n");
    }
    if (!pid) return _wfail(out, mx, "ERROR: Invalid syntax. Usage: taskkill [/F] /PID <pid>\n");
    // a forced kill sends SIGKILL; without /F it sends SIGTERM.
    const char* av[3] = { "kill", force ? "-9" : "-15", pid };
    return LinuxCmds::cmd_kill(sh, 3, av, out, mx);
}

int WindowsCmds::cmd_systeminfo(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    KLSConfig* kc = KLS::GetConfig();
    int p = _wa(out, 0, mx, "Host Name:                 ");
    p = _wa(out, p, mx, kc && kc->hostname[0] ? kc->hostname : "kurono");
    p = _wa(out, p, mx, "\nOS Name:                   Kurono OS 0.7.9\n");
    p = _wa(out, p, mx, "System Type:               x64-based PC\n");
    p = _wa(out, p, mx, "Processor(s):              ");
    p = _wai(out, p, mx, (int)SMP::OnlineCount());
    p = _wa(out, p, mx, " online\nTotal Physical Memory:     ");
    p = _war(out, p, mx, PMM::GetTotalMemory() >> 20, 0);
    p = _wa(out, p, mx, " MB\nAvailable Physical Memory: ");
    p = _war(out, p, mx, PMM::GetFreeMemory() >> 20, 0);
    return _wa(out, p, mx, " MB\n");
}

int WindowsCmds::cmd_ipconfig(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    int p = _wa(out, 0, mx, "Kurono IP Configuration\n\n");
    if (!TCPStack::IsUp()) return _wa(out, p, mx, "   No network connection.\n");
    static const char* const label[4] = {
        "   IPv4 Address. . . . . . . . . . : ", "   Subnet Mask . . . . . . . . . . : ",
        "   Default Gateway . . . . . . . . : ", "   DNS Server. . . . . . . . . . . : " };
    const uint32_t v[4] = { TCPStack::GetIP(), TCPStack::GetSubnetMask(), TCPStack::GetGateway(), TCPStack::GetDNS() };
    for (int i = 0; i < 4; i++) {
        char b[16];
        TCPStack::FormatIP(v[i], b);
        p = _wa(out, p, mx, label[i]);
        p = _wa(out, p, mx, v[i] ? b : "none");
        p = _wac(out, p, mx, '\n');
    }
    return p;
}

int WindowsCmds::cmd_ver(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    return _wa(out, 0, mx, "\nKurono OS [Version 0.7.9]\n");
}

// path-based recursive tree printer for a directory on a mounted volume (the
// node-based _print_tree above cannot see volume entries).  It materialises the
// listing so the "last child" connector matches the KVFS output.
static int _print_tree_path(const char* dir, char* out, int p, int mx, int depth) {
    const int CAP = 512;
    KVFSEntry* ents = (KVFSEntry*)KernelHeap::Alloc(sizeof(KVFSEntry) * CAP);
    if (!ents) return p;
    int n = 0, start = 0;
    for (;;) {
        int next = 0;
        int got = KVFS::ListNode(dir, start, ents + n, CAP - n, &next, nullptr, nullptr);
        if (got <= 0) break;
        n += got;
        if (n >= CAP || next <= start) break;
        start = next;
    }
    for (int i = 0; i < n && p < mx - 100; i++) {
        bool isdir = (ents[i].type == KVFS_DIR || ents[i].type == KVFS_MOUNTPOINT);
        for (int d = 0; d < depth; d++) {
            if (d == depth - 1)
                p = _wa(out, p, mx, (i == n - 1) ? "└── " : "├── ");
            else
                p = _wa(out, p, mx, "│   ");
        }
        p = _wa(out, p, mx, ents[i].name);
        p = _wac(out, p, mx, '\n');
        if (isdir && depth < 6) {
            PathBuf cp;
            VfsWalk::JoinPath(cp, KVFS_MAX_PATH, dir, ents[i].name);
            p = _print_tree_path(cp, out, p, mx, depth + 1);
        }
    }
    KernelHeap::Free(ents);
    return p;
}

int WindowsCmds::cmd_tree(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    const char* path = (argc > 1) ? argv[1] : ".";
    KVFSStatInfo dst;
    if (KVFS::StatInfo(path, &dst, false) != KVFS_OK ||
        (dst.type != KVFS_DIR && dst.type != KVFS_MOUNTPOINT))
        return _wfail(out, mx, "Invalid path\n");

    int p = 0;
    p = _wa(out, p, mx, path);
    p = _wac(out, p, mx, '\n');
    if (VfsWalk::OnMount(path)) return _print_tree_path(path, out, p, mx, 1);

    KVFSNode* dir = KVFS::ResolvePath(path);
    if (!dir || dir->type != KVFS_DIR) return _wfail(out, mx, "Invalid path\n");
    p = _print_tree(dir, out, p, mx, 1);
    return p;
}

int WindowsCmds::cmd_attrib(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh;
    if (argc < 2) return _wa(out, 0, mx, "Displays or changes file attributes.\n");
    KVFSStatInfo st;
    if (KVFS::StatInfo(argv[1], &st, false) != KVFS_OK) return _wfail(out, mx, "File not found\n");

    int p = 0;
    p = _wa(out, p, mx, (st.type == KVFS_DIR || st.type == KVFS_MOUNTPOINT) ? "D " : "  ");
    p = _wa(out, p, mx, (st.mode & 0200) ? "  " : "R ");
    p = _wa(out, p, mx, "       ");
    p = _wa(out, p, mx, argv[1]);
    p = _wac(out, p, mx, '\n');
    return p;
}

int WindowsCmds::cmd_chkdsk(KuronoShell* sh, int argc, const char** argv, char* out, int mx) {
    (void)sh; (void)argc; (void)argv;
    // a disk in use cannot be checked here; Recovery has fsck and ntfsfix for it.
    return _wfail(out, mx, "chkdsk: cannot check a disk that is in use. Kurono Recovery has fsck and ntfsfix for this.\n");
}
