// mmaptest - prove exec + mmap of regular files that live on an ext4 volume
// (datafs worker). Run with a mounted ext4 volume (kurono.ext4test-style runner);
// every path below is a volume-relative path with no kvfs node, so it routes to ext4.
//
// cases:
//   mmap:   create a ~300 KB pattern file on the volume, then
//             - MAP_PRIVATE PROT_READ: every byte matches
//             - MAP_PRIVATE PROT_READ|PROT_EXEC: maps, readable (the .so map shape)
//             - MAP_FIXED overlay inside the map: same bytes at the same offsets
//             - MAP_SHARED PROT_READ: snapshot matches
//             - MAP_SHARED PROT_WRITE: refused cleanly (no file page cache yet)
//             - tail past EOF inside the last page reads zero
//             - coherency: after write(2), a fresh mapping sees the new bytes
//   exec:   copy this program's own ELF onto the volume and execve() it there; the
//           child (argv[1] "x-child") prints a marker and exits 0.
//
// last line: "MMAPTEST: PASS" or "MMAPTEST: FAIL <reason>".
#define _GNU_SOURCE
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>

// the test directory: /e4d on the legacy test volume, or MMAPBASE (e.g. a mounted
// /mnt/d) so the same program exercises the mount-table path too.
#define FSIZE     300000u          // not page aligned: exercises the zero tail
#define PAGE      4096u

static char g_base[96] = "/e4d";
static char g_map_path[128];
static char g_exec_path[128];
static int g_fails;
static char g_reason[96];
static void bpath(char* out, const char* name) {
    int k = 0;
    while (g_base[k] && k < 80) { out[k] = g_base[k]; k++; }
    out[k++] = '/';
    while (*name && k < 120) out[k++] = *name++;
    out[k] = 0;
}

static void out(const char* s) { if (s && *s) (void)!write(1, s, strlen(s)); }
static void fail(const char* what, long a) {
    char line[160]; int n = 0;
    const char* pre = "[mmap] FAIL ";
    while (*pre && n < 150) line[n++] = *pre++;
    const char* w = what ? what : "";
    while (*w && n < 140) line[n++] = *w++;
    if (!g_fails) {
        char* p = g_reason;
        w = what ? what : "";
        while (*w && p < g_reason + sizeof(g_reason) - 24) *p++ = *w++;
        if (a != -1) { *p++ = ' '; char t[24]; int k = 0; unsigned long u = (unsigned long)a;
            if (!u) t[k++] = '0';
            while (u) { t[k++] = (char)('0' + (int)(u % 10)); u /= 10; }
            while (k) *p++ = t[--k]; }
        *p = 0;
    }
    g_fails++;
    if (a != -1) { line[n++] = ' '; char t[24]; int k = 0; unsigned long u = (unsigned long)a;
        if (!u) t[k++] = '0';
        while (u && n < 155) { t[k++] = (char)('0' + (int)(u % 10)); u /= 10; }
        while (k) line[n++] = t[--k]; }
    line[n++] = '\n';
    (void)!write(1, line, (size_t)n);
}
static inline uint8_t pat(uint64_t i) { return (uint8_t)(i * 31u + (i >> 8) * 7u + 5u); }

static int make_file(void) {
    int fd = open(g_map_path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) { fail("create open", errno); return -1; }
    static uint8_t buf[65536];
    for (uint64_t off = 0; off < FSIZE; off += sizeof(buf)) {
        size_t n = FSIZE - off < sizeof(buf) ? (size_t)(FSIZE - off) : sizeof(buf);
        for (size_t i = 0; i < n; i++) buf[i] = pat(off + i);
        ssize_t w = write(fd, buf, n);
        if (w != (ssize_t)n) { fail("create write", errno); close(fd); return -1; }
    }
    close(fd);
    return 0;
}

static int test_mmap(void) {
    if (make_file() != 0) return -1;
    int fd = open(g_map_path, O_RDONLY);
    if (fd < 0) { fail("reopen", errno); return -1; }

    // fstat and the lseek return value on an ext4 fd (firefox sizes an archive this
    // way; a wrong lseek return made its omni.ja mmap length 0 -> corrupt).
    {
        struct stat st;
        if (fstat(fd, &st) != 0 || (uint64_t)st.st_size != FSIZE) fail("fstat size", (long)st.st_size);
        off_t end = lseek(fd, 0, SEEK_END);
        if (end != (off_t)FSIZE) fail("lseek SEEK_END", (long)end);
        off_t cur = lseek(fd, 1234, SEEK_SET);
        if (cur != 1234) fail("lseek SEEK_SET", (long)cur);
        if (lseek(fd, 0, SEEK_SET) != 0) fail("lseek SEEK_SET 0", errno);
    }

    uint8_t* p = (uint8_t*)mmap(NULL, FSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) { fail("private RO mmap", errno); close(fd); return -1; }
    for (uint64_t i = 0; i < FSIZE; i++)
        if (p[i] != pat(i)) { fail("private RO byte", (long)i); break; }
    // tail past EOF in the last (partly filled) page is zero
    uint64_t tail_end = (FSIZE + PAGE - 1) & ~(uint64_t)(PAGE - 1);
    for (uint64_t i = FSIZE; i < tail_end; i++)
        if (p[i] != 0) { fail("zero tail", (long)i); break; }

    // PROT_EXEC: the shape ld.so uses for a .so segment
    uint8_t* px = (uint8_t*)mmap(NULL, FSIZE, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
    if (px == MAP_FAILED) fail("private EXEC mmap", errno);
    else { if (px[0] != pat(0) || px[FSIZE - 1] != pat(FSIZE - 1)) fail("EXEC bytes", -1); munmap(px, FSIZE); }

    // MAP_FIXED overlay of a range already mapped from the same fd+offset
    uint8_t* pf = (uint8_t*)mmap(p + PAGE, 8 * PAGE, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, PAGE);
    if (pf == MAP_FAILED) fail("MAP_FIXED overlay", errno);
    else for (uint64_t i = 0; i < 8 * PAGE; i++)
        if (p[PAGE + i] != pat(PAGE + i)) { fail("MAP_FIXED bytes", (long)i); break; }
    munmap(p, FSIZE);

    // MAP_SHARED: one frame per page, shared by every mapping and process of the
    // file. Map a read-only view and a writable view (two independent opens) and
    // prove a write through one is seen through the other, then that munmap wrote
    // it back to the file. This is the SQLite "-shm" shape.
    uint8_t* ps = (uint8_t*)mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, 0);
    if (ps == MAP_FAILED) fail("shared RO mmap", errno);
    else {
        if (ps[100] != pat(100)) fail("shared RO byte", ps[100]);
        int fd2 = open(g_map_path, O_RDWR);
        uint8_t* pw = fd2 >= 0 ? (uint8_t*)mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd2, 0)
                               : (uint8_t*)MAP_FAILED;
        if (pw == MAP_FAILED) fail("shared RW mmap", errno);
        else {
            pw[100] = 0x5A;                                  // write through the RW view
            if (ps[100] != 0x5A) fail("shared RW not visible in RO map", ps[100]);
            if (pw[100] != 0x5A) fail("shared RW readback", pw[100]);
            munmap(pw, PAGE);                                // -> writeback drains
            int rfd = open(g_map_path, O_RDONLY);              // plain read must see it
            if (rfd >= 0) {
                uint8_t b = 0;
                if (pread(rfd, &b, 1, 100) != 1 || b != 0x5A) fail("shared writeback to file", b);
                close(rfd);
            } else fail("shared writeback reopen", errno);
        }
        if (fd2 >= 0) close(fd2);
        munmap(ps, PAGE);
    }
    close(fd);

    // live-map coherence: a write(2) to the file must be seen by an existing
    // MAP_SHARED mapping (the ext4_write_user -> Ext4MapFileWritten hook).
    fd = open(g_map_path, O_RDWR);
    if (fd < 0) fail("coherence live open", errno);
    else {
        uint8_t* pm = (uint8_t*)mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, 0);
        volatile uint8_t* vp = pm;   // reload across the pwrite, not a cached register
        if (pm == MAP_FAILED) fail("coherence live mmap", errno);
        else {
            if (vp[200] != pat(200)) fail("coherence live pre", vp[200]);
            uint8_t nb = 0x3C;
            if (pwrite(fd, &nb, 1, 200) != 1) fail("coherence live pwrite", errno);
            else if (vp[200] != 0x3C) fail("write(2) not seen in live map", vp[200]);
            munmap(pm, PAGE);
        }
        close(fd);
    }

    // coherency: write(2) to the file, then a fresh mapping must see the new bytes
    fd = open(g_map_path, O_RDWR);
    if (fd < 0) { fail("coherency open", errno); return -1; }
    uint8_t b = 0xAB;
    if (pwrite(fd, &b, 1, 100) != 1) fail("coherency write", errno);
    else {
        uint8_t* pc = (uint8_t*)mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
        if (pc == MAP_FAILED) fail("coherency mmap", errno);
        else { if (pc[100] != 0xAB) fail("coherency byte", pc[100]); munmap(pc, PAGE); }
    }
    close(fd);
    return 0;
}

// processes that end without munmap keep their shared pages as the file's pages. a
// parent's view keeps working, and what they wrote reaches the file. teardown must not
// free a frame that the page set still hands out, or the next process's memory would
// show up in the file.
#define XPG 8
static int test_exit_shared(void) {
    char path[128]; bpath(path, "xshare.bin");
    static uint8_t z[XPG * PAGE];
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0) { fail("xshare create", errno); return -1; }
    memset(z, 0x11, sizeof z);
    if (write(fd, z, sizeof z) != (ssize_t)sizeof z) { fail("xshare write", errno); close(fd); return -1; }
    volatile uint8_t* view = (uint8_t*)mmap(NULL, sizeof z, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED) { fail("xshare mmap", errno); close(fd); return -1; }
    for (int r = 0; r < 24 && !g_fails; r++) {
        int inherit = r & 1;   // odd rounds write through the mapping fork handed over
        pid_t pid = fork();
        if (pid == 0) {
            volatile uint8_t* m = inherit ? view : (uint8_t*)mmap(NULL, sizeof z, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (m == MAP_FAILED) _exit(9);
            for (int k = 0; k < XPG; k++) m[k * PAGE + 5] = (uint8_t)(r + k + 1);
            _exit(0);
        }
        int st = 0; waitpid(pid, &st, 0);
        if (st) { fail("xshare child", st); break; }
        // take whatever the exit freed and fill it
        uint8_t* junk = (uint8_t*)mmap(NULL, 512 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (junk != MAP_FAILED) memset(junk, 0xEE, 512 * PAGE);
        for (int k = 0; k < XPG; k++) {
            if (view[k * PAGE + 5] != (uint8_t)(r + k + 1)) { fail("xshare child write lost", view[k * PAGE + 5]); break; }
            if (view[k * PAGE + 6] != 0x11) { fail("xshare page overwritten", view[k * PAGE + 6]); break; }
        }
        if (junk != MAP_FAILED) munmap(junk, 512 * PAGE);
    }
    munmap((void*)view, sizeof z);
    // nobody else maps it: msync, one more write, exit. the last write must be in the file.
    pid_t pid = fork();
    if (pid == 0) {
        volatile uint8_t* m = (uint8_t*)mmap(NULL, sizeof z, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (m == MAP_FAILED) _exit(9);
        m[7] = 0x71; msync((void*)m, sizeof z, MS_SYNC); m[7] = 0x72;
        _exit(0);
    }
    int st = 0; waitpid(pid, &st, 0);
    void* poke = mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (poke != MAP_FAILED) munmap(poke, PAGE);
    uint8_t b = 0;
    if (pread(fd, &b, 1, 7) != 1 || b != 0x72) fail("xshare write after msync lost at exit", b);
    // mremap keeps the mapping shared and shows the new pages of a grown file
    if (ftruncate(fd, 12 * PAGE) != 0) fail("xshare grow", errno);
    uint8_t* a = (uint8_t*)mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (a != MAP_FAILED) {
        uint8_t* g = (uint8_t*)mremap(a, 2 * PAGE, 4 * PAGE, MREMAP_MAYMOVE);
        if (g == MAP_FAILED) fail("xshare mremap", errno);
        else {
            g[3 * PAGE + 9] = 0x42; g[9] = 0x43;
            munmap(g, 4 * PAGE);
            uint8_t c = 0, d = 0;
            if (pread(fd, &c, 1, 3 * PAGE + 9) != 1 || pread(fd, &d, 1, 9) != 1 || c != 0x42 || d != 0x43) fail("xshare mremap not shared", c * 256 + d);
        }
    } else fail("xshare mmap 2", errno);
    close(fd); unlink(path);
    return 0;
}

static int test_exec(void) {
    // copy this program onto the volume and exec it there. The runner seeds g_exec_path
    // through the kernel path, so the copy is optional; if a readable source is found
    // it proves create+copy+exec through syscalls too.
    const char* self = "/usr/bin/mmaptest";
    int in = open(self, O_RDONLY);
    if (in < 0) {
        char p[256];
        ssize_t sn = readlink("/proc/self/exe", p, sizeof(p) - 1);
        if (sn > 0) { p[sn] = 0; in = open(p, O_RDONLY); }
    }
    if (in >= 0) {
        int outfd = open(g_exec_path, O_CREAT | O_TRUNC | O_WRONLY, 0755);
        if (outfd < 0) { fail("create copy", errno); close(in); return -1; }
        static uint8_t cbuf[65536];
        for (;;) {
            ssize_t r = read(in, cbuf, sizeof(cbuf));
            if (r < 0) { fail("copy read", errno); break; }
            if (r == 0) break;
            if (write(outfd, cbuf, (size_t)r) != r) { fail("copy write", errno); break; }
        }
        close(in); close(outfd);
    }
    struct stat exst;
    if (stat(g_exec_path, &exst) != 0 || exst.st_size <= 0) { fail("exec target missing", errno); return -1; }

    pid_t pid = fork();
    if (pid < 0) { fail("fork", errno); return -1; }
    if (pid == 0) {
        char* av[] = { (char*)g_exec_path, (char*)"x-child", NULL };
        execve(g_exec_path, av, NULL);
        _exit(127);   // exec failed
    }
    int st = 0;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) { fail("exec child", WIFEXITED(st) ? WEXITSTATUS(st) : -1); return -1; }
    return 0;
}

// eviction stress: map more MAP_SHARED pages than the shared pool holds (8192), each
// file mapped then unmapped in turn, so slot reclaim (and, when a file's last page is
// reclaimed, its entry recycle) is exercised. 18 x 2 MiB = 9216 pages.
#define NEV 18
#define ESZ (2u * 1024u * 1024u)
static int test_evict(void) {
    static uint8_t buf[65536];
    char path[128];
    for (int f = 0; f < NEV; f++) {
        int n = 0; const char* pfx = g_base; while (*pfx && n < 100) path[n++] = *pfx++;
        path[n++] = '/'; path[n++] = 'e'; path[n++] = 'v';
        char d[8]; int k = 0; int v = f;
        if (!v) d[k++] = '0';
        while (v) { d[k++] = (char)('0' + v % 10); v /= 10; }
        while (k) path[n++] = d[--k];
        const char* suf = ".bin"; while (*suf) path[n++] = *suf++;
        path[n] = 0;
        int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
        if (fd < 0) { fail("evict create", errno); return -1; }
        for (uint64_t off = 0; off < ESZ; off += sizeof(buf)) {
            size_t c = ESZ - off < sizeof(buf) ? (size_t)(ESZ - off) : sizeof(buf);
            for (size_t i = 0; i < c; i++) buf[i] = pat(off + i);
            if (write(fd, buf, c) != (ssize_t)c) { fail("evict write", errno); close(fd); return -1; }
        }
        uint8_t* p = (uint8_t*)mmap(NULL, ESZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) { fail("evict mmap", errno); close(fd); return -1; }
        for (uint64_t o = 0; o < ESZ; o += PAGE) p[o] = (uint8_t)(f + 1);
        munmap(p, ESZ);
        uint8_t b = 0;
        if (pread(fd, &b, 1, 0) != 1 || b != (uint8_t)(f + 1)) fail("evict writeback", b);
        close(fd);
    }
    return 0;
}

// exec a real program from the volume; absent -> skip, exec-fail (127) or nonzero -> fail.
static int run_prog_env(const char* path, const char* a0, const char* a1, const char* a2,
                        char* const* envp) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0) return 0;   // not seeded
    pid_t pid = fork();
    if (pid < 0) { fail("run fork", errno); return -1; }
    if (pid == 0) {
        char* av[4]; int n = 0;
        av[n++] = (char*)a0;
        if (a1) av[n++] = (char*)a1;
        if (a2) av[n++] = (char*)a2;
        av[n] = 0;
        execve(path, av, envp);
        _exit(127);
    }
    int stt = 0; waitpid(pid, &stt, 0);
    int code = WIFEXITED(stt) ? WEXITSTATUS(stt) : -1;
    if (code != 0) { fail(path, code); return -1; }
    out("[mmap] ran "); out(path); out(" from the volume\n");
    return 1;
}
static int run_prog(const char* path, const char* a0, const char* a1, const char* a2) {
    return run_prog_env(path, a0, a1, a2, NULL);
}
// a #! script on the volume: the kernel must read the "#!" line from ext4 and run the
// interpreter (here sh -> the embedded busybox). Brief item 1.
static void test_script(void) {
    char pbuf[128]; bpath(pbuf, "sc.sh");
    const char* p = pbuf;
    int fd = open(p, O_CREAT | O_TRUNC | O_WRONLY, 0755);
    if (fd < 0) return;                        // can't create: skip
    const char* s = "#!/bin/sh\necho scriptok\n";
    (void)!write(fd, s, strlen(s));
    close(fd);
    run_prog(p, "sc.sh", NULL, NULL);
}

static void test_programs(void) {
    char pb[128];
    bpath(pb, "busybox"); run_prog(pb, "busybox", "echo", "hi");
    bpath(pb, "bash"); run_prog(pb, "bash", "-c", "echo hi");
    bpath(pb, "git"); run_prog(pb, "git", "--version", NULL);
    // the dynamic musl PIE, with LD_LIBRARY_PATH=<base> so musl loads libc/libfoo.so
    // FROM the volume through mmap(fd, MAP_PRIVATE) - the library map path.
    char ebuf[128]; int k = 0;
    const char* ep = "LD_LIBRARY_PATH="; while (*ep) ebuf[k++] = *ep++;
    const char* bp = g_base; while (*bp && k < 120) ebuf[k++] = *bp++;
    ebuf[k] = 0;
    char* envp[2] = { ebuf, NULL };
    bpath(pb, "dyntest"); run_prog_env(pb, "dyntest", NULL, NULL, envp);
}

int main(int argc, char** argv) {
    const char* be = getenv("MMAPBASE");
    if (be && be[0] == '/' && strlen(be) < sizeof(g_base) - 16) {
        int k = 0; while (be[k]) { g_base[k] = be[k]; k++; } g_base[k] = 0;
    }
    bpath(g_map_path, "mmap.bin");
    bpath(g_exec_path, "mmap.exec");
    if (argc > 1 && strcmp(argv[1], "x-child") == 0) {
        out("MMAPTEST: child ok (running from the ext4 volume)\n");
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "evict") == 0) {
        test_evict();
        if (g_fails) { out("MMAPTEST: FAIL "); out(g_reason); out("\n"); return 1; }
        out("MMAPTEST: PASS (evict)\n");
        return 0;
    }
    test_mmap();
    test_exit_shared();
    test_exec();
    test_script();
    test_programs();
    if (g_fails) {
        out("MMAPTEST: FAIL ");
        out(g_reason);
        out("\n");
        return 1;
    }
    out("MMAPTEST: PASS\n");
    return 0;
}
