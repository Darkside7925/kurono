// kvfs self-test (kurono.kvfstest=1): deletes and writes, on ram files and a
// fat32 volume made in ram only; no disk is touched.
#include "kvfs_test.h"
#include "../drivers/serial.h"
#include "../fs/fat32.h"
#include "../fs/kvfs.h"
#include "../fs/vfs_walk.h"
#include "../kernel/heap.h"
#include "../proc/scheduler.h"
#include "../system/limits.h"

namespace {

int g_bad;
void say(const char* s) { SerialLogger::Log(s); }
void check(const char* what, bool good) {
    say("[kvfstest] "); say(what); say(good ? ": ok\r\n" : ": FAILED\r\n");
    if (!good) g_bad++;
}
bool holds(const char* p, const char* want) {
    char b[64]; int n = KVFS::ReadString(p, b, (int)sizeof(b));
    if (n <= 0) return false;
    int i = 0; while (want[i] && i < n && b[i] == want[i]) i++;
    return !want[i];
}
void name_of(char* out, const char* dir, int i) {
    int p = 0; while (dir[p]) { out[p] = dir[p]; p++; }
    out[p++] = '/'; out[p++] = 'f';
    for (int d = 1000; d; d /= 10) out[p++] = (char)('0' + i / d % 10);
    out[p] = 0;
}

void links() {
    KVFS::Mkdirs("/home/user/.kt/t"); KVFS::Mkdirs("/home/user/.kt/e");
    KVFS::WriteString("/home/user/.kt/t/f", "keep");
    KVFS::Symlink("/home/user/.kt/l1", "/home/user/.kt/t");
    int r = VfsWalk::RmTree("/home/user/.kt/l1");
    check("a8 file manager delete of a link keeps the target", r == KVFS_OK && holds("/home/user/.kt/t/f", "keep") && !KVFS::Exists("/home/user/.kt/l1"));
    KVFS::Mkdirs("/home/user/.kt/t"); KVFS::WriteString("/home/user/.kt/t/f", "keep");
    KVFS::Symlink("/home/user/.kt/l2", "/home/user/.kt/t");
    r = KVFS::RmTree("/home/user/.kt/l2");
    KVFSStatInfo si;
    check("a8 KVFS::RmTree of a link keeps the target", r == KVFS_OK && holds("/home/user/.kt/t/f", "keep") && KVFS::StatInfo("/home/user/.kt/l2", &si, true) != KVFS_OK);
    KVFS::Symlink("/home/user/.kt/le", "/home/user/.kt/e");
    r = KVFS::Rmdir("/home/user/.kt/le");
    check("rmdir of a link does not remove the folder it points at", r != KVFS_OK && KVFS::IsDir("/home/user/.kt/e"));
    KVFS::Mkdirs("/home/user/.kt/out"); KVFS::WriteString("/home/user/.kt/out/inner", "keep");
    KVFS::Mkdirs("/home/user/.kt/del");
    KVFS::Symlink("/home/user/.kt/del/tolink", "/home/user/.kt/out");
    r = VfsWalk::RmTree("/home/user/.kt/del");
    check("a8 recursive delete of a folder does not descend a link in it", r == KVFS_OK && !KVFS::Exists("/home/user/.kt/del") && holds("/home/user/.kt/out/inner", "keep"));
    KVFS::Symlink("/home/user/.kt/la", "/home/user/.kt/lb");
    KVFS::Symlink("/home/user/.kt/lb", "/home/user/.kt/la");
    r = VfsWalk::RmTree("/home/user/.kt/la");
    check("a8 deleting one link of a loop ends the call and keeps the other", r == KVFS_OK && !KVFS::Exists("/home/user/.kt/la") && KVFS::StatInfo("/home/user/.kt/lb", &si, true) == KVFS_OK);
    KVFS::Unlink("/home/user/.kt/lb");
    KVFS::WriteString("/home/user/.kt/t/f", "keep");
    KVFS::Symlink("/home/user/.kt/mvlink", "/home/user/.kt/t");
    r = KVFS::Move("/home/user/.kt/mvlink", "/home/user/.kt/mvlink2");
    check("a8 moving a link moves the link, not the folder", r == KVFS_OK && holds("/home/user/.kt/t/f", "keep") && KVFS::StatInfo("/home/user/.kt/mvlink2", &si, true) == KVFS_OK && KVFS::StatInfo("/home/user/.kt/mvlink", &si, true) != KVFS_OK);
    VfsWalk::RmTree("/home/user/.kt");
}

// more open files than the orphan table holds (512) when many is set
void open_removed(const char* what, int count) {
    static int fd[600];
    char p[96];
    KVFS::Mkdirs("/home/user/.ko/sub");
    int opened = 0;
    for (int i = 0; i < count; i++) {
        name_of(p, "/home/user/.ko/sub", i);
        KVFS::WriteString(p, "mine");
        fd[i] = KVFS::Open(p, 1);
        if (fd[i] < 0) break;
        opened++;
    }
    const int r = KVFS::RmTree("/home/user/.ko");
    KVFS::WriteString("/home/user/.kother", "theirs");
    const int other = KVFS::Open("/home/user/.kother", 1);
    bool reused = false, read_ok = true;
    for (int i = 0; i < opened; i++) {
        if (fd[i] == other) reused = true;
        char b[8] = {0};
        if (KVFS::Read(fd[i], b, 4) != 4 || b[0] != 'm' || b[3] != 'e') read_ok = false;
    }
    say("[kvfstest] opened "); SerialLogger::LogDec(opened); say("\r\n");
    check(what, r == KVFS_OK && opened > 0 && !reused && read_ok && !KVFS::Exists("/home/user/.ko"));
    for (int i = 0; i < opened; i++) if (fd[i] != other) KVFS::Close(fd[i]);
    if (other >= 0) KVFS::Close(other);
    KVFS::Unlink("/home/user/.kother");
}

void open_twice() {
    const uint32_t before = Limits::Peak(Limits::ORPHANS);
    KVFS::WriteString("/home/user/.kw", "twice");
    const int a = KVFS::Open("/home/user/.kw", 1);
    const int b = KVFS::Open("/home/user/.kw", 1);
    const int r = KVFS::RmTree("/home/user/.kw");
    const uint32_t used = Limits::Peak(Limits::ORPHANS);
    char x[8] = {0}, y[8] = {0};
    bool ok = a >= 0 && b >= 0 && r == KVFS_OK && !KVFS::Exists("/home/user/.kw") && used <= before + 1;
    if (a >= 0 && KVFS::Read(a, x, 5) != 5) ok = false;
    if (b >= 0 && KVFS::Read(b, y, 5) != 5) ok = false;
    if (x[0] != 't' || x[4] != 'e' || y[0] != 't' || y[4] != 'e') ok = false;
    check("open twice: a removed file is detached once and both holders still read it", ok);
    if (a >= 0) KVFS::Close(a);
    if (b >= 0) KVFS::Close(b);
}

void exclusive_create() {
    KVFS::Unlink("/home/user/.kx");
    const int a = KVFS::CreateFileExclusive("/home/user/.kx", 0644);
    KVFS::WriteString("/home/user/.kx", "keep");
    const int b = KVFS::CreateFileExclusive("/home/user/.kx", 0644);
    KVFS::Mkdirs("/home/user/.kxd");
    const int c = KVFS::CreateFileExclusive("/home/user/.kxd", 0644);
    const bool ok = a == KVFS_OK && b == KVFS_ERR_EXISTS && c == KVFS_ERR_EXISTS && holds("/home/user/.kx", "keep");
    check("exclusive create returns EXISTS for an existing file or folder and keeps it", ok);
    KVFS::RmTree("/home/user/.kx");
    KVFS::Rmdir("/home/user/.kxd");
}

void big_tree() {
    char p[96];
    const size_t before = KernelHeap::GetUsed();
    KVFS::Mkdirs("/home/user/.kb");
    static char body[4000];
    for (int i = 0; i < 1500; i++) { name_of(p, "/home/user/.kb", i); KVFS::WriteFile(p, body, sizeof(body)); }
    const size_t full = KernelHeap::GetUsed();
    KVFS::RmTree("/home/user/.kb");
    const size_t after = KernelHeap::GetUsed();
    say("[kvfstest] heap kb before "); SerialLogger::LogDec((int)(before >> 10)); say(" full "); SerialLogger::LogDec((int)(full >> 10));
    say(" after "); SerialLogger::LogDec((int)(after >> 10)); say("\r\n");
    check("a6 a removed big folder gives its memory back", full > before + (4u << 20) && after < before + (1u << 20));
}

uint8_t* g_disk;
const uint32_t DISK = 1u << 20;
int rd(uint64_t o, uint32_t n, void* b, void*) { if (o + n > DISK) return -1; for (uint32_t i = 0; i < n; i++) ((uint8_t*)b)[i] = g_disk[o + i]; return 0; }
int wr(uint64_t o, uint32_t n, const void* b, void*) { if (o + n > DISK) return -1; for (uint32_t i = 0; i < n; i++) g_disk[o + i] = ((const uint8_t*)b)[i]; return 0; }
void put(uint32_t o, uint32_t v, int n) { for (int i = 0; i < n; i++) g_disk[o + i] = (uint8_t)(v >> (8 * i)); }

void fat_replace() {
    if (FAT32::IsMounted() || !(g_disk = (uint8_t*)KernelHeap::Alloc(DISK))) { say("[kvfstest] a3 NOT RUN\r\n"); return; }
    for (uint32_t i = 0; i < DISK; i++) g_disk[i] = 0;
    put(11, 512, 2); put(13, 1, 1); put(14, 32, 2); put(16, 1, 1); put(32, DISK / 512, 4); put(36, 16, 4); put(44, 2, 4);
    g_disk[82] = 'F'; g_disk[83] = 'A'; g_disk[84] = 'T'; g_disk[85] = '3'; g_disk[86] = '2';
    put(32 * 512, 0x0FFFFFF8u, 4); put(32 * 512 + 4, 0x0FFFFFFFu, 4); put(32 * 512 + 8, 0x0FFFFFFFu, 4);
    bool good = FAT32::Mount(rd, wr, nullptr, 0) == 0;
    uint64_t total = 0, free0 = 0, free1 = 0;
    good = good && FAT32::WriteFile("/A.TXT", "old", 3) == 0;
    if (good) FAT32::StatFs(&total, &free0);
    good = good && FAT32::WriteFile("/A.TXT", "newer", 5) == 0;
    if (good) FAT32::StatFs(&total, &free1);
    char b[16] = {0};
    good = good && FAT32::ReadFile("/A.TXT", b, sizeof(b)) == 5 && b[0] == 'n' && b[4] == 'r';
    check("a3 fat32 write over a file that is there", good && free1 == free0);
    FAT32::Unmount();
    KernelHeap::Free(g_disk);
}

// the code writes past the end of its buffer here.
void borrowed() {
    static uint8_t image[8192];
    for (int i = 0; i < 8192; i++) image[i] = (uint8_t)(i * 13 + 1);
    for (int way = 0; way < 2; way++) {
        const char* p = way ? "/home/user/.kbp" : "/home/user/.kbw";
        KVFS::WriteFileStatic(p, image, sizeof(image));
        const int fd = KVFS::Open(p, 3);
        const int n = way ? KVFS::PWrite(fd, "ZZZZ", 4, 0) : KVFS::Write(fd, "ZZZZ", 4);
        KVFSNode* node = KVFS::Resolve(p);
        bool good = n == 4 && node && node->size == sizeof(image) && node->content_capacity >= node->size;
        for (int i = 4; good && i < 8192; i++) if (node->content[i] != image[i]) good = false;
        check(way ? "a1 pwrite into a borrowed file" : "a1 write into a borrowed file", good);
        KVFS::Close(fd);
        KVFS::Unlink(p);
    }
}

// the media folders come from the KURONO MEDIA folder; a delete must reach FAT32 or the
// files are back after the next start. the ktest checks after a cold start.
void media_folder() {
    if (!KVFS::Exists("/home/user/Videos/Sub Folder")) return;
    // a clip in the folder is open: the delete must check the whole tree first and change nothing
    const int fd = KVFS::Open("/home/user/Videos/Busy Folder/Playing Clip.mp4", 1);
    const int br = VfsWalk::RmTree("/home/user/Videos/Busy Folder");
    const bool kept = KVFS::Exists("/home/user/Videos/Busy Folder") &&
                      KVFS::Exists("/home/user/Videos/Busy Folder/First Clip.mp4") &&
                      KVFS::Exists("/home/user/Videos/Busy Folder/Playing Clip.mp4");
    check("media folder delete with an open clip is BUSY and leaves every clip", fd >= 0 && br == KVFS_ERR_BUSY && kept);
    if (fd >= 0) KVFS::Close(fd);
    int r = VfsWalk::RmTree("/home/user/Videos/Sub Folder");
    check("media folder delete: folder gone in ram, sibling kept", r == KVFS_OK && !KVFS::Exists("/home/user/Videos/Sub Folder") && KVFS::Exists("/home/user/Videos/My Long Clip.mp4"));
}

}  // namespace

[[noreturn]] void KvfsTestEntry() {
    Scheduler::SleepMs(3000);
    links();
    media_folder();
    open_twice();
    exclusive_create();
    open_removed("a5 a removed folder leaves open files to their holders", 1);
    open_removed("a5 the same with more open files than the orphan table", 600);
    big_tree();
    fat_replace();
    borrowed();
    say(g_bad ? "[kvfstest] done FAILED\r\n" : "[kvfstest] done PASS\r\n");
    for (;;) Scheduler::SleepMs(10000);
}
