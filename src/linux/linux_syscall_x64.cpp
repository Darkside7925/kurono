// the x86_64 SYSCALL fast path for the Linux ABI. the asm stub syscall_entry_x64
// (src/hal/syscall_entry.asm) switches stacks and calls SyscallEntryX64Handler. the number is
// translated to the i386 one used by LinuxSyscall::Dispatch. arguments keep their full 64-bit
// values, so binaries that ld-kurono places above 4 GB get intact pointers.

#include "../virt/hypervisor.h"
#include "../fs/pathbuf.h"
#include "linux_syscall.h"
#include "ls_internal.h"   // MmUserScope (race 9)
#include "ls_proclim.h"
#include "../drivers/serial.h"
#include "../drivers/cpu_detect.h"   // bounded cpuid feature checks
#include "../drivers/timer.h"
#include "../hal/hal.h"
#include "../kernel/userspace.h"
#include "../proc/scheduler.h"   // full Process def for LinuxProcess::task->exe_path
#include "../kernel/vmm.h"     // user-page check before the sctrace.fail path print
#include "../kernel/memcensus.h"   // lowmem trigger
#include "../proc/smp.h"         // cpu index in the [ff] trace
#include "../kernel/udf.h"       // SYS_UDF_CALL -> user driver framework proxy
#include "../kernel/kld_broker.h" // SYS_KLD_CALL -> linux-driver container pci broker
#include "../drivers/audio_r3.h" // SYS_KAUD_CALL -> ring-3 audio daemon broker
#include "../ui/live_wallpaper.h"  // SYS_KWP_CALL -> live wallpaper daemon
#include "../drivers/timer.h"    // GetRealMs64 for clock_nanosleep ABSTIME
#include "../kernel/time.h"      // RealtimeBaseSeconds for REALTIME abs targets
#include "../kernel/pmm.h"       // sysinfo ram totals
#include "uaccess.h"             // AccessOk for sysinfo
int64_t linux_lseek64_impl(int fd, int64_t offset, uint32_t whence);   // ls_fs.cpp
extern uint64_t linux_shm_total_bytes();   // linux_syscall.cpp

// Globals shared with syscall_entry.asm: the kernel stack the fast-path stub
// switches to, and a one-slot stash for the user rsp across that switch (every
// other register is captured into the InterruptFrame the stub builds).
extern "C" {
    volatile uint64_t g_kernel_syscall_rsp    = 0;
    volatile uint64_t g_user_syscall_rsp_save = 0;
}

namespace {

// a crypto-quality random source. firefox's tls would not trust the old predictable
// generator, so this uses a chacha20 stream keyed from hardware entropy and reseeded
// at intervals.
static inline uint32_t rotl32(uint32_t x, int r) { return (x << r) | (x >> (32 - r)); }

static void chacha20_block(const uint32_t key[8], uint64_t counter, uint32_t out[16]) {
    uint32_t s[16] = {
        0x61707865u, 0x3320646eu, 0x79622d32u, 0x6b206574u,   // "expand 32-byte k"
        key[0], key[1], key[2], key[3], key[4], key[5], key[6], key[7],
        (uint32_t)counter, (uint32_t)(counter >> 32), 0u, 0u
    };
    uint32_t x[16];
    for (int i = 0; i < 16; i++) x[i] = s[i];
    #define KQR(a,b,c,d) \
        x[a]+=x[b]; x[d]^=x[a]; x[d]=rotl32(x[d],16); \
        x[c]+=x[d]; x[b]^=x[c]; x[b]=rotl32(x[b],12); \
        x[a]+=x[b]; x[d]^=x[a]; x[d]=rotl32(x[d], 8); \
        x[c]+=x[d]; x[b]^=x[c]; x[b]=rotl32(x[b], 7);
    for (int r = 0; r < 10; r++) {          // 20 rounds = 10 double rounds
        KQR(0,4, 8,12) KQR(1,5, 9,13) KQR(2,6,10,14) KQR(3,7,11,15)
        KQR(0,5,10,15) KQR(1,6,11,12) KQR(2,7, 8,13) KQR(3,4, 9,14)
    }
    #undef KQR
    for (int i = 0; i < 16; i++) out[i] = x[i] + s[i];
}

// hardware entropy, cpuid-gated. cf=1 means the value is valid, except on amd
// parts with old microcode (ryzen 3000, family 15h after a sleep), which answer
// all ones, and zen 5, which can answer zero: neither is ever a key.
static bool hw_random_ok(uint64_t r) { return r != 0 && r != ~0ull; }
static bool cpu_rdseed64(uint64_t* v) {
    static int has = -1;
    if (has < 0) has = CPUDetect::HasRDSEED() ? 1 : 0;   // leaf 7 is bounds-checked there
    if (!has) return false;
    for (int t = 0; t < 32; t++) {
        uint64_t r; uint8_t ok;
        asm volatile("rdseed %0; setc %1" : "=r"(r), "=qm"(ok));
        if (ok && hw_random_ok(r)) { *v = r; return true; }
        asm volatile("pause");
    }
    return false;
}
static bool cpu_rdrand64(uint64_t* v) {
    static int has = -1;
    if (has < 0) {
        uint32_t a, b, c, d;
        asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1u), "c"(0u));
        has = (c >> 30) & 1u;   // ecx bit 30 = rdrand
    }
    if (!has) return false;
    for (int t = 0; t < 32; t++) {
        uint64_t r; uint8_t ok;
        asm volatile("rdrand %0; setc %1" : "=r"(r), "=qm"(ok));
        if (ok && hw_random_ok(r)) { *v = r; return true; }
        asm volatile("pause");
    }
    return false;
}

static uint64_t entropy64() {
    uint64_t v = 0;
    if (cpu_rdseed64(&v)) return v;
    if (cpu_rdrand64(&v)) return v;
    // last resort: tsc jitter folded through splitmix64, weak but only reachable on
    // hardware with no rng.
    uint32_t lo, hi;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    uint64_t z = (((uint64_t)hi << 32) | lo) + 0x9e3779b97f4a7c15ull;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

static int64_t crng_fill(uint8_t* dst, uint64_t n) {
    static uint32_t key[8];
    static uint64_t counter = 0;
    static uint64_t since_reseed = ~0ull;   // force a seed on first use
    // one caller at a time: two cpus could take the same counter and hand two programs
    // the same bytes. irqs off, held for at most one 256 byte chunk by most callers.
    static volatile int busy = 0;
    uint64_t irqf;
    asm volatile("pushfq; popq %0; cli" : "=r"(irqf) :: "memory");
    while (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) asm volatile("pause");
    if (since_reseed >= 64 * 1024) {
        for (int i = 0; i < 8; i += 2) {
            uint64_t e = entropy64();
            key[i]     ^= (uint32_t)e;
            key[i + 1] ^= (uint32_t)(e >> 32);
        }
        uint32_t lo, hi;
        asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
        key[0] ^= lo; key[7] ^= hi;   // fold the clock in so two boots never share a stream
        since_reseed = 0;
    }
    uint64_t done = 0;
    while (done < n) {
        uint32_t block[16];
        chacha20_block(key, counter++, block);
        uint64_t take = n - done; if (take > 64) take = 64;
        const uint8_t* src = (const uint8_t*)block;
        for (uint64_t i = 0; i < take; i++) dst[done + i] = src[i];
        done += take;
    }
    since_reseed += n;
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
    if (irqf & 0x200) asm volatile("sti" ::: "memory");
    return (int64_t)n;
}

// x86_64 to i386 syscall number translation. only the numbers we support are listed, anything
// else returns -ENOSYS.
struct NrMap { uint32_t x64; uint32_t i386; };

constexpr NrMap kNrMap[] = {
    {  0,   3 },  // read
    {  1,   4 },  // write
    {  2,   5 },  // open
    {  3,   6 },  // close
    // nr 5 (fstat) handled directly in SyscallEntryX64Handler - it must fill
    // the 64-bit struct stat, not the i386 layout the LSYS_FSTAT handler writes.
    {  8,  19 },  // lseek
    {  9,  90 },  // mmap (anon ok, file-backed not supported)
    { 10, 125 },  // mprotect (stubbed in i386 dispatch)
    { 11,  91 },  // munmap
    { 12,  45 },  // brk
    { 16,  54 },  // ioctl
    { 20, 146 },  // writev
    { 21,  33 },  // access
    { 32,  41 },  // dup
    { 33,  63 },  // dup2
    // 35 (nanosleep) is an explicit case now: the table route fed the amd64
    // 64-bit timespec into the i386 32-bit parser (tv_nsec read the HIGH half
    // of tv_sec = 0), so every sub-second sleep returned instantly - the 10k/s
    // sleep-loop syscall storm. see case 35 below.
    { 39,  20 },  // getpid
    { 60,   1 },  // exit
    { 63, 122 },  // uname
    { 79, 183 },  // getcwd
    { 80,  12 },  // chdir
    { 83,  39 },  // mkdir
    { 84,  40 },  // rmdir
    { 87,  10 },  // unlink
    {102,  24 },  // getuid
    {104,  47 },  // getgid
    {107,  49 },  // geteuid
    {108,  50 },  // getegid
    {110,  64 },  // getppid
    {217, 220 },  // getdents64
    {228, 265 },  // clock_gettime
    {231, 252 },  // exit_group
    // broadened static-musl / ffmpeg syscall surface. these route to
    //    i386 dispatch handlers verified to exist; lsys_ macros guarantee the
    //    correct internal id even where x64 and i386 numbers collide.
    // nr 4 (stat), 6 (lstat), 262 (newfstatat) handled directly in
    // SyscallEntryX64Handler so they fill the 64-bit struct stat layout.
    {   7, LSYS_POLL },          // poll
    {  17, LSYS_PREAD64 },       // pread64
    {  18, LSYS_PWRITE64 },      // pwrite64
    {  23, LSYS_SELECT },        // select
    {  26, LSYS_MSYNC },         // msync
    {  28, LSYS_MADVISE },       // madvise
    {  40, LSYS_SENDFILE },      // sendfile
    {  56, LSYS_CLONE },         // clone (thread flags fail soft -> single threaded)
    {  57, LSYS_FORK },          // fork -> COW CloneUserProcess (firefox spawns content procs)
    {  58, LSYS_FORK },          // vfork -> fork: shared-stack vfork broke posix_spawn
    {  59, LSYS_EXECVE },        // execve -> sys_execve (firefox child re-execs)
    { 247, LSYS_WAITID },        // waitid
    {  61, LSYS_WAITPID },       // wait4 -> sys_waitpid (rusage ignored; parent reaps children)
    {  97, LSYS_GETRLIMIT },     // getrlimit -> existing rlimit handler
    { 160, LSYS_SETRLIMIT },     // setrlimit -> shared rlimit handler
    { 302, LSYS_PRLIMIT64 },     // prlimit64 -> existing rlimit handler
    {  72, LSYS_FCNTL },         // fcntl
    {  74, LSYS_FSYNC },         // fsync
    {  75, LSYS_FDATASYNC },     // fdatasync
    { 162, LSYS_SYNC },          // sync: commit + flush mounted volumes
    {  77, LSYS_FTRUNCATE },     // ftruncate
    {  99, LSYS_SYSINFO },       // sysinfo
    { 186, LSYS_GETTID },        // gettid
    { 202, LSYS_FUTEX },         // futex (critical: musl locks/once/tls)
    { 157, LSYS_PRCTL },         // prctl PR_SET_NAME/GET_NAME (thread comm)
    { 229, LSYS_CLOCK_GETRES },  // clock_getres
    { 234, LSYS_TGKILL },        // tgkill
    // real signal delivery + a few ex-stubs now implemented
    { 13, LSYS_RT_SIGACTION },   // rt_sigaction (stores the handler table)
    { 14, LSYS_RT_SIGPROCMASK }, // rt_sigprocmask (honours block/unblock/setmask)
    { 15, LSYS_RT_SIGRETURN },   // rt_sigreturn (restores the sigframe)
    { 131, LSYS_SIGALTSTACK },   // sigaltstack (real alternate signal stacks)
    { 24, LSYS_SCHED_YIELD },    // sched_yield -> real sibling-thread yield
    { 73, LSYS_FLOCK },          // flock -> real whole-file advisory lock
    { 324, LSYS_MEMBARRIER },    // membarrier -> real cross-core barrier
    { 332, LSYS_STATX },         // statx
    // socket family: x86_64 has direct socket syscalls (i386 multiplexed
    //    them through socketcall). without these, any networked / wayland /
    //    ipc client's socket() returns -ENOSYS at the first call.
    {  41, LSYS_SOCKET },        // socket
    {  42, LSYS_CONNECT },       // connect
    {  43, LSYS_ACCEPT },        // accept
    {  44, LSYS_SENDTO },        // sendto
    {  45, LSYS_RECVFROM },      // recvfrom
    {  46, LSYS_SENDMSG },       // sendmsg (carries scm_rights fd passing)
    {  47, LSYS_RECVMSG },       // recvmsg
    {  48, LSYS_SHUTDOWN },      // shutdown
    {  49, LSYS_BIND },          // bind
    {  50, LSYS_LISTEN },        // listen
    {  51, LSYS_GETSOCKNAME },   // getsockname
    {  52, LSYS_GETPEERNAME },   // getpeername
    {  53, LSYS_SOCKETPAIR },    // socketpair
    {  54, LSYS_SETSOCKOPT },    // setsockopt
    {  55, LSYS_GETSOCKOPT },    // getsockopt
    { 288, LSYS_ACCEPT4 },       // accept4
    { 319, LSYS_MEMFD_CREATE },  // memfd_create (wl_shm pools / posix shm)
    {  22, LSYS_PIPE },          // pipe
    { 293, LSYS_PIPE2 },         // pipe2
    // async I/O event surface: route the amd64 numbers to the real
    //    epoll/eventfd/timerfd/poll handlers so glib's main loop (firefox)
    //    gets actual readiness events. epoll_wait(232) and epoll_pwait(281)
    //    share one handler; same for eventfd/signalfd variants.
    { 232, LSYS_EPOLL_WAIT },     // epoll_wait
    { 233, LSYS_EPOLL_CTL },      // epoll_ctl
    { 281, LSYS_EPOLL_WAIT },     // epoll_pwait (the mask: MaskedWait)
    { 291, LSYS_EPOLL_CREATE1 },  // epoll_create1
    { 270, LSYS_PSELECT6 },       // pselect6
    { 271, LSYS_PPOLL },          // ppoll
    { 284, LSYS_EVENTFD2 },       // eventfd  (legacy: initval only)
    { 290, LSYS_EVENTFD2 },       // eventfd2
    { 283, LSYS_TIMERFD_CREATE }, // timerfd_create
    { 286, LSYS_TIMERFD_SETTIME },// timerfd_settime
    { 287, LSYS_TIMERFD_GETTIME },// timerfd_gettime
    { 282, LSYS_SIGNALFD4 },      // signalfd  (stub)
    { 289, LSYS_SIGNALFD4 },      // signalfd4 (stub)
    { 294, LSYS_INOTIFY_INIT1 },  // inotify_init1 (stub fd)
    { 254, LSYS_INOTIFY_ADD_WATCH },// inotify_add_watch (no-op)
    { 255, LSYS_INOTIFY_RM_WATCH }, // inotify_rm_watch (no-op)
    // the x86-64 syscall number table for the fast path; a call not listed here
    // returns -ENOSYS even if its handler exists.
    {  25, LSYS_MREMAP },
    {  27, LSYS_MINCORE },
    {  34, LSYS_PAUSE },
    {  36, LSYS_GETITIMER },
    {  37, LSYS_ALARM },
    {  38, LSYS_SETITIMER },
    {  62, LSYS_KILL_ },
    { 100, LSYS_TIMES },
    { 101, LSYS_PTRACE },
    { 103, LSYS_SYSLOG },
    { 105, LSYS_SETUID_ },
    { 106, LSYS_SETGID_ },
    { 109, LSYS_SETPGID },
    { 111, LSYS_GETPGRP },
    { 112, LSYS_SETSID },
    { 113, LSYS_SETREUID_ },
    { 114, LSYS_SETREGID_ },
    { 115, LSYS_GETGROUPS },
    { 116, LSYS_SETGROUPS },
    { 117, LSYS_SETRESUID },
    { 118, LSYS_GETRESUID },
    { 119, LSYS_SETRESGID },
    { 120, LSYS_GETRESGID },
    { 121, LSYS_GETPGID },
    { 122, LSYS_SETFSUID },
    { 123, LSYS_SETFSGID },
    { 124, LSYS_GETSID },
    { 125, LSYS_CAPGET },
    { 126, LSYS_CAPSET },
    { 127, LSYS_RT_SIGPENDING },
    { 130, LSYS_RT_SIGSUSPEND },   // rt_sigsuspend
    { 128, LSYS_RT_SIGTIMEDWAIT },
    { 222, LSYS_TIMER_CREATE },    // posix timers
    { 223, LSYS_TIMER_SETTIME },
    { 224, LSYS_TIMER_GETTIME },
    { 225, LSYS_TIMER_GETOVERRUN },
    { 226, LSYS_TIMER_DELETE },
    { 129, LSYS_RT_SIGQUEUEINFO },
    { 135, LSYS_PERSONALITY },
    { 136, LSYS_USTAT },
    { 137, LSYS_STATFS_ },
    { 138, LSYS_FSTATFS_ },
    { 139, LSYS_SYSFS },
    { 140, LSYS_GETPRIORITY },
    { 141, LSYS_SETPRIORITY },
    { 142, LSYS_SCHED_SETPARAM },
    { 143, LSYS_SCHED_GETPARAM },
    { 144, LSYS_SCHED_SETSCHEDULER },
    { 145, LSYS_SCHED_GETSCHEDULER },
    { 146, LSYS_SCHED_GET_PRIORITY_MAX },
    { 147, LSYS_SCHED_GET_PRIORITY_MIN },
    { 148, LSYS_SCHED_RR_GET_INTERVAL },
    { 149, LSYS_MLOCK },
    { 150, LSYS_MUNLOCK },
    { 151, LSYS_MLOCKALL },
    { 152, LSYS_MUNLOCKALL },
    { 155, LSYS_PIVOT_ROOT },
    { 159, LSYS_ADJTIMEX },
    { 161, LSYS_CHROOT },
    { 163, LSYS_ACCT },
    { 165, LSYS_MOUNT },
    { 166, LSYS_UMOUNT2 },
    { 167, LSYS_SWAPON },
    { 168, LSYS_SWAPOFF },
    { 169, LSYS_REBOOT },
    { 170, LSYS_SETHOSTNAME },   // sethostname
    { 171, LSYS_SETDOMAINNAME }, // setdomainname
    { 179, LSYS_QUOTACTL },
    { 188, LSYS_SETXATTR },
    { 189, LSYS_LSETXATTR },
    { 190, LSYS_FSETXATTR },
    { 191, LSYS_GETXATTR },
    { 192, LSYS_LGETXATTR },
    { 193, LSYS_FGETXATTR },
    { 194, LSYS_LISTXATTR },
    { 195, LSYS_LLISTXATTR },
    { 196, LSYS_FLISTXATTR },
    { 197, LSYS_REMOVEXATTR },
    { 198, LSYS_LREMOVEXATTR },
    { 199, LSYS_FREMOVEXATTR },
    { 200, LSYS_TKILL },
    { 309, LSYS_GETCPU },   // sched_getcpu()
    { 203, LSYS_SCHED_SETAFFINITY },
    { 204, LSYS_SCHED_GETAFFINITY },
    { 212, LSYS_LOOKUP_DCOOKIE },
    { 221, LSYS_POSIX_FADVISE },
    { 227, LSYS_CLOCK_SETTIME },
    { 29, LSYS_SHMGET }, { 30, LSYS_SHMAT }, { 31, LSYS_SHMCTL }, { 67, LSYS_SHMDT },
    { 64, LSYS_SEMGET }, { 65, LSYS_SEMOP }, { 66, LSYS_SEMCTL }, { 220, LSYS_SEMTIMEDOP },
    { 68, LSYS_MSGGET }, { 69, LSYS_MSGSND }, { 70, LSYS_MSGRCV }, { 71, LSYS_MSGCTL },
    { 132, LSYS_UTIME }, { 235, LSYS_UTIMES }, { 164, LSYS_SETTIMEOFDAY }, { 133, LSYS_MKNOD },
    { 237, LSYS_MBIND },
    { 238, LSYS_SET_MEMPOLICY },
    { 239, LSYS_GET_MEMPOLICY },
    { 246, LSYS_KEXEC_LOAD },
    { 248, LSYS_ADD_KEY },
    { 249, LSYS_REQUEST_KEY },
    { 250, LSYS_KEYCTL },
    { 251, LSYS_IOPRIO_SET },
    { 252, LSYS_IOPRIO_GET },
    { 253, LSYS_INOTIFY_INIT1 },   // inotify_init -> init1 with flags 0
    { 256, LSYS_MIGRATE_PAGES },
    { 258, LSYS_MKDIRAT },         // mkdirat
    { 261, LSYS_FUTIMESAT },
    { 263, LSYS_UNLINKAT },        // unlinkat, honours at_removedir
    { 265, LSYS_LINKAT },
    { 266, LSYS_SYMLINKAT },
    { 268, LSYS_FCHMODAT },
    { 90, LSYS_CHMOD },       // chmod(path, mode)
    { 91, LSYS_FCHMOD },      // fchmod(fd, mode)
    { 92, LSYS_CHOWN_PATH },       // chown(path, uid, gid)
    { 94, LSYS_CHOWN_PATH },       // lchown(path, uid, gid)
    { 269, LSYS_FACCESSAT },
    { 272, LSYS_UNSHARE },
    { 275, LSYS_SPLICE },
    { 276, LSYS_TEE },
    { 277, LSYS_SYNC_FILE_RANGE },
    { 278, LSYS_VMSPLICE },
    { 279, LSYS_MOVE_PAGES },
    { 280, LSYS_UTIMENSAT },
    { 285, LSYS_FALLOCATE },
    { 292, LSYS_DUP3 },
    { 295, LSYS_PREADV },
    { 296, LSYS_PWRITEV },
    { 297, LSYS_RT_TGSIGQUEUEINFO },
    { 298, LSYS_PERF_EVENT_OPEN },
    { 299, LSYS_RECVMMSG },
    { 300, LSYS_FANOTIFY_INIT_ },
    { 301, LSYS_FANOTIFY_MARK_ },
    { 303, LSYS_NAME_TO_HANDLE_AT },
    { 304, LSYS_OPEN_BY_HANDLE_AT },
    { 305, LSYS_CLOCK_ADJTIME },
    { 306, LSYS_SYNC },            // syncfs: flushes every mounted volume
    { 307, LSYS_SENDMMSG },
    { 308, LSYS_SETNS },
    { 310, LSYS_PROCESS_VM_READV },
    { 311, LSYS_PROCESS_VM_WRITEV },
    { 314, LSYS_SCHED_SETATTR },
    { 315, LSYS_SCHED_GETATTR },
    { 316, LSYS_RENAMEAT2 },
    { 317, LSYS_SECCOMP },
    { 320, LSYS_KEXEC_FILE_LOAD },
    { 321, LSYS_BPF },
    { 323, LSYS_USERFAULTFD },
    { 326, LSYS_COPY_FILE_RANGE },
    { 327, LSYS_PREADV2 },
    { 328, LSYS_PWRITEV2 },
    { 424, LSYS_PIDFD_SEND_SIG },
    { 425, LSYS_IO_URING_SETUP },
    { 426, LSYS_IO_URING_ENTER },
    { 427, LSYS_IO_URING_REGISTER },
    { 434, LSYS_PIDFD_OPEN_ },
    { 435, LSYS_CLONE3 },
    { 436, LSYS_CLOSE_RANGE },
    { 437, LSYS_OPENAT2 },
    { 438, LSYS_PIDFD_GETFD },
    { 439, LSYS_FACCESSAT2 },
    { 441, LSYS_EPOLL_PWAIT2 },
    { 444, LSYS_LANDLOCK_CREATE },
    { 445, LSYS_LANDLOCK_ADD },
    { 446, LSYS_LANDLOCK_RESTRICT },
    { 447, LSYS_MEMFD_SECRET },
};

constexpr int kNrMapCount = sizeof(kNrMap) / sizeof(kNrMap[0]);

// the allowlist of calls that are correct no-ops. anything that once was a stub but
// has real work now routes to a handler, and remaining entries are justified one by one.
constexpr uint32_t kStubOk[] = {
    334,  // rseq - restartable sequences are a per-cpu fast-path OPTIMIZATION glibc
          // registers; musl (firefox's libc) never uses them. returning success
          // without real rseq support is safe because the abi guarantees a correct
          // non-accelerated fallback (we simply never restart the sequence).
    // 157 (prctl) is routed to the real LSYS_PRCTL handler via kNrMap so PR_SET_NAME
    // records the thread name (comm); the handler returns 0 for every other op.
    187,  // readahead - advisory prefetch; mozglue ReadAhead()s each .so before
          // dlopen and treated -ENOSYS as fatal, breaking XPCOMGlueLoad of the
          // libmozgtk->libxkbcommon chain. no-op success is correct - the data is
          // read on demand anyway.
};

constexpr int kStubOkCount = sizeof(kStubOk) / sizeof(kStubOk[0]);

bool find_stub_ok(uint64_t nr) {
    for (int i = 0; i < kStubOkCount; i++) {
        if (kStubOk[i] == (uint32_t)nr) return true;
    }
    return false;
}

bool translate_nr(uint64_t x64_nr, uint32_t* out_i386) {
    for (int i = 0; i < kNrMapCount; i++) {
        if (kNrMap[i].x64 == (uint32_t)x64_nr) {
            *out_i386 = kNrMap[i].i386;
            return true;
        }
    }
    return false;
}

}  // namespace

// crypto-grade entropy shared by getrandom(2) and /dev/(u)random. delegates to
// the file-static chacha20 crng above.
int64_t LinuxSyscall::GetRandomBytes(void* buf, uint64_t n) {
    if (!buf || n == 0) return 0;
    return crng_fill((uint8_t*)buf, n);
}

// last 32 syscalls of firefox's main thread (linux pid 100). the gui loop
// dumps them every 20s, so a stalled main thread shows what it is blocked in -
// a thread blocked for good makes no more syscalls, so it can't dump itself.
struct FfmRec { uint32_t nr; uint64_t a0, a1, a2; };
static FfmRec g_ffm_ring[32];
static volatile uint32_t g_ffm_head = 0;

extern bool g_fftrace;
extern "C" void ff_main_ring_dump() {
    if (!g_fftrace) return;
    static uint32_t s_last = 0;
    uint32_t tn = Timer::GetRealMs();
    if (tn - s_last < 20000u) return;
    s_last = tn;
    uint32_t head = g_ffm_head;
    if (head == 0) return;
    SerialLogger::Log("[ffmain] n="); SerialLogger::LogDec((int)head);
    uint32_t start = head > 32 ? head - 32 : 0;
    for (uint32_t i = start; i < head; i++) {
        const FfmRec& r = g_ffm_ring[i & 31];
        SerialLogger::Log(" ");  SerialLogger::LogDec((int)r.nr);
        SerialLogger::Log("("); SerialLogger::LogHex((uint32_t)r.a0);
        SerialLogger::Log(","); SerialLogger::LogHex((uint32_t)r.a1);
        SerialLogger::Log(","); SerialLogger::LogHex((uint32_t)r.a2);
        SerialLogger::Log(")");
    }
    SerialLogger::Log("\r\n");
}

static int64_t SyscallEntryX64Inner(uint64_t nr,
                                    uint64_t a0, uint64_t a1,
                                    uint64_t a2, uint64_t a3,
                                    uint64_t a4, uint64_t a5);

// kurono.sctrace=1: low-noise strace. logs the first call of every syscall
// number and the first time each (number, errno) pair comes back negative, so
// a big foreign binary shows exactly which syscalls fail and how.
bool g_sctrace = false;
static uint64_t g_sc_t0 = 0;           // per-call tsc stamp (best effort; SMP races only blur the stats)
static uint64_t g_sc_cyc[512];
uint64_t g_sctrace_after_ms = 0;  // kurono.sctrace.ms=N: with sctrace=2, only after N ms uptime
int g_sctrace_minpid = 0;      // kurono.sctrace.pid=N: with sctrace=2, only pids >= N
bool g_sctrace_all = false;   // kurono.sctrace=2: log EVERY syscall on entry (capped)
bool g_sctrace_fail = false;  // kurono.sctrace.fail=1: failing syscall returns
int g_sctrace_onepid = 0;      // `kos trace <pid>`: every syscall entry and failing return of ONE linux pid, set at runtime
extern "C" int64_t SyscallEntryX64Handler(uint64_t nr,
                                          uint64_t a0, uint64_t a1,
                                          uint64_t a2, uint64_t a3,
                                          uint64_t a4, uint64_t a5) {
    if (g_sctrace_onepid) {
        static int none = 0;
        LinuxProcess* lo = LinuxSyscall::Current();
        if (lo && (int)lo->pid == g_sctrace_onepid && none < 200000) {
            none++;
            SerialLogger::Log("[sa] pid="); SerialLogger::LogDec((int)lo->pid);
            SerialLogger::Log(" nr="); SerialLogger::LogDec((int)nr);
            SerialLogger::Log(" "); SerialLogger::LogHex64(a0);
            SerialLogger::Log(" "); SerialLogger::LogHex64(a1);
            SerialLogger::Log(" "); SerialLogger::LogHex64(a2);
            SerialLogger::Log("\r\n");
        }
    }
    if (g_sctrace_all) {
        static int nall = 0;
        LinuxProcess* lq0 = LinuxSyscall::Current();
        if (nall < 20000 && (int)(lq0 ? lq0->pid : 0) >= g_sctrace_minpid &&
            (g_sctrace_after_ms == 0 || Timer::GetRealMs64() >= g_sctrace_after_ms)) {
            nall++;
            LinuxProcess* lq = lq0;
            SerialLogger::Log("[sa] pid="); SerialLogger::LogDec(lq ? (int)lq->pid : -1);
            SerialLogger::Log(" nr="); SerialLogger::LogDec((int)nr);
            SerialLogger::Log(" "); SerialLogger::LogHex64(a0);
            SerialLogger::Log(" "); SerialLogger::LogHex64(a1);
            SerialLogger::Log(" "); SerialLogger::LogHex64(a2);
            SerialLogger::Log("\r\n");
        }
    }
    if (g_sctrace && nr < 512) {
        // hot-syscall census every 3 s, printed from the syscall path itself so it still
        // shows when the cooperative kernel is starved by a spinning user thread.
        static uint32_t hot[512];
        uint64_t* hot_cyc = g_sc_cyc;
        static uint64_t last_ms = 0;
        static uint64_t la0[512], la1[512], la2[512];
        static int lpid[512];
        hot[nr]++; la0[nr] = a0; la1[nr] = a1; la2[nr] = a2;
        g_sc_t0 = __builtin_ia32_rdtsc();
        { LinuxProcess* lh = LinuxSyscall::Current(); lpid[nr] = lh ? (int)lh->pid : -1; }
        uint64_t now = Timer::GetRealMs64();
        if (last_ms == 0) last_ms = now;
        if (now - last_ms >= 3000) {
            last_ms = now;
            for (int k = 0; k < 4; k++) {
                int best = -1; uint32_t bc = 0;
                for (int i = 0; i < 512; i++) if (hot[i] > bc) { bc = hot[i]; best = i; }
                if (best < 0 || bc < 50) break;
                SerialLogger::Log("[sc] hot avg_us="); SerialLogger::LogDec((int)(hot_cyc[best] / bc / 2882));
                SerialLogger::Log("[sc] hot nr="); SerialLogger::LogDec(best);
                SerialLogger::Log(" n="); SerialLogger::LogDec((int)bc);
                SerialLogger::Log(" pid="); SerialLogger::LogDec(lpid[best]);
                SerialLogger::Log(" a0="); SerialLogger::LogHex64(la0[best]);
                SerialLogger::Log(" a1="); SerialLogger::LogHex64(la1[best]);
                SerialLogger::Log(" a2="); SerialLogger::LogHex64(la2[best]);
                SerialLogger::Log("\r\n");
                hot[best] = 0;
            }
            for (int i = 0; i < 512; i++) { hot[i] = 0; hot_cyc[i] = 0; }
        }
    }
    if (MemCensus::Enabled()) MemCensus::CheckLow();   // census builds only: catch a transient pmm drain
    Process* entry_task = Scheduler::GetCurrentProcess();
    int64_t r = SyscallEntryX64Inner(nr, a0, a1, a2, a3, a4, a5);
    // a syscall that parked (a restart frame: poll, a drm or /mnt LKL request) may
    // return here with another task current and its address space loaded: the
    // probes below must not read the parked caller's user pointers then.
    const bool same_task = Scheduler::GetCurrentProcess() == entry_task;
    // kurono.sctrace.fail=1 logs every failing syscall return (capped), with pid,
    // nr, ret, a0 and the path for path syscalls, to find what a spawned child trips
    // over before execve. honours kurono.sctrace.pid and kurono.sctrace.ms.
    if (g_sctrace_onepid && r < 0) {
        LinuxProcess* lo = LinuxSyscall::Current();
        if (lo && (int)lo->pid == g_sctrace_onepid) {
            SerialLogger::Log("[sx] pid="); SerialLogger::LogDec((int)lo->pid);
            SerialLogger::Log(" nr="); SerialLogger::LogDec((int)nr);
            SerialLogger::Log(" ret="); SerialLogger::LogDec((int)r);
            SerialLogger::Log("\r\n");
        }
    }
    if (g_sctrace_fail && r < 0 && (r != -11 || nr == 56 || nr == 57 || nr == 58 || nr == 59 || nr == 435) &&
        (g_sctrace_after_ms == 0 || Timer::GetRealMs64() >= g_sctrace_after_ms)) {
        static int nf = 0;
        LinuxProcess* lf = LinuxSyscall::Current();
        if (nf < 4000 && lf && (int)lf->pid >= g_sctrace_minpid) {
            nf++;
            SerialLogger::Log("[sx] pid="); SerialLogger::LogDec((int)lf->pid);
            SerialLogger::Log(" nr="); SerialLogger::LogDec((int)nr);
            SerialLogger::Log(" r="); SerialLogger::LogDec((int)r);
            SerialLogger::Log(" a0="); SerialLogger::LogHex64(a0);
            uint64_t pp = 0;
            if (nr == 59 || nr == 2 || nr == 4 || nr == 6 || nr == 21 || nr == 80) pp = a0;
            if (nr == 257 || nr == 262 || nr == 332 || nr == 269) pp = a1;
            // print the path only if both pages it may span are mapped USER pages: the failing
            // call may well be an EFAULT on a bad pointer.
            if (pp > 0x1000 && pp < 0x0000800000000000ULL &&
                (KernelVMM::QueryPageFlags(pp) & PTE_USER) && (KernelVMM::QueryPageFlags(pp + 80) & PTE_USER)) {
                // SMAP: the path is user memory; copy it before printing.
                char pb[82];
                if (UAccess::StrNCopyFromUser(pb, pp, sizeof(pb)) >= 0) {
                    SerialLogger::Log(" ");
                    SerialLogger::Log(pb);
                }
            }
            SerialLogger::Log("\r\n");
        }
    }
    if (g_sctrace && nr < 512 && g_sc_t0) { g_sc_cyc[nr] += __builtin_ia32_rdtsc() - g_sc_t0; g_sc_t0 = 0; }
    // [op] every open/openat result (capped), with the path - one line per file the runtime
    // touches.
    if (same_task && g_sctrace && (nr == 2 || nr == 257)) {
        static int nop = 0;
        uint64_t pp = (nr == 2) ? a0 : a1;
        if (nop < 400 && pp > 0x1000) {
            // SMAP: the opened path is the caller's user string; copy it.
            char pb[92];
            if (UAccess::StrNCopyFromUser(pb, pp, sizeof(pb)) >= 0) {
                nop++;
                LinuxProcess* lo = LinuxSyscall::Current();
                SerialLogger::Log("[op] pid="); SerialLogger::LogDec(lo ? (int)lo->pid : -1);
                SerialLogger::Log(" ret="); SerialLogger::LogDec((int)r);
                SerialLogger::Log(" fl="); SerialLogger::LogHex((uint32_t)(nr == 2 ? a1 : a2));
                SerialLogger::Log(" ");
                SerialLogger::Log(pb);
                SerialLogger::Log("\r\n");
            }
        }
    }
    // [rd] first returns of read() on each fd number per boot, with the fd's type and path,
    // so a spinning reader shows what it is spinning on.
    if (g_sctrace && nr == 0 && a0 < 64) {
        static uint8_t seen_rd[64][3];   // [fd][0=pos,1=zero,2=neg]
        int cls = r > 0 ? 0 : (r == 0 ? 1 : 2);
        static int rd_extra = 0;
        LinuxProcess* lx = LinuxSyscall::Current();
        bool thr = lx && lx->pid >= 104 && cls == 1 && rd_extra < 4;
        if (!seen_rd[a0][cls] || thr) {
            seen_rd[a0][cls] = 1;
            if (thr) rd_extra++;
            LinuxProcess* lr = LinuxSyscall::Current();
            SerialLogger::Log("[rd] pid="); SerialLogger::LogDec(lr ? (int)lr->pid : -1);
            SerialLogger::Log(" fd="); SerialLogger::LogDec((int)a0);
            SerialLogger::Log(" ret="); SerialLogger::LogDec((int)r);
            if (lr && lr->fds[a0].open) {
                SerialLogger::Log(" type="); SerialLogger::LogDec((int)lr->fds[a0].type);
                SerialLogger::Log(" path="); SerialLogger::Log(fd_path(&lr->fds[a0]));
            }
            if (lr && cls == 1) {   // dump the first 12 fd types + backend ids for a zero-returning read
                SerialLogger::Log(" tab=");
                for (int k = 0; k < 12; k++) {
                    SerialLogger::LogDec(lr->fds[k].open ? (int)lr->fds[k].type : -1);
                    SerialLogger::Log(":"); SerialLogger::LogDec(lr->fds[k].backend_fd); SerialLogger::Log(" ");
                }
                SerialLogger::Log("fdsptr="); SerialLogger::LogHex64((uint64_t)(uintptr_t)lr->fds);
            }
            SerialLogger::Log("\r\n");
        }
    }
    // epoll visibility for event-loop runtimes (bun/node/libuv): every epoll_ctl and the
    // first returns of epoll_wait/pwait/pwait2.
    if (g_sctrace && (nr == 233 || nr == 232 || nr == 281 || nr == 441)) {
        static int nep = 0;
        if (nep < 600) {
            if (nr == 233) {
                nep++;
                // SMAP: a3 is the caller's epoll_event; copy it in.
                uint32_t ev = 0; if (a3) UAccess::CopyFromUser(&ev, a3, sizeof(ev));
                SerialLogger::Log("[ep] ctl epfd="); SerialLogger::LogDec((int)a0);
                SerialLogger::Log(" op="); SerialLogger::LogDec((int)a1);
                SerialLogger::Log(" fd="); SerialLogger::LogDec((int)a2);
                SerialLogger::Log(" ev="); SerialLogger::LogHex((uint32_t)ev);
                SerialLogger::Log(" ret="); SerialLogger::LogDec((int)r);
                SerialLogger::Log("\r\n");
            } else if (r > 0 && a1) {
                static int nret = 0;
                if (nret < 400) {
                    nret++; nep++;
                    // SMAP: a1 is the caller's packed epoll_event array (12 bytes each);
                    // copy the first one.
                    uint32_t e[3] = {0, 0, 0};
                    if (UAccess::CopyFromUser(e, a1, sizeof(e)) == 0) {
                        SerialLogger::Log("[ep] wait nr="); SerialLogger::LogDec((int)nr);
                        SerialLogger::Log(" n="); SerialLogger::LogDec((int)r);
                        SerialLogger::Log(" ev0="); SerialLogger::LogHex(e[0]);
                        SerialLogger::Log(" data0="); SerialLogger::LogHex(e[1]);
                        SerialLogger::Log(" timeout="); SerialLogger::LogHex64(nr == 441 ? 0 : a3);
                        SerialLogger::Log("\r\n");
                    }
                }
            }
        }
    }
    // [icuopen] corruptor hunt: every stat/lstat/newfstatat/access/open/openat
    // whose path mentions "icu", any result, with the path (and st_size/st_mode
    // after a successful stat). the failing ICU init stat()s the data file and
    // gives up without ever opening it; the [fficu] probe below never saw that.
    //
    if (g_fftrace && same_task && (nr == 2 || nr == 257 || nr == 4 || nr == 6 || nr == 262 || nr == 21)) {
        static int s_io_logs = 0;
        uint64_t pp = (nr == 257 || nr == 262) ? a1 : a0;
        if (s_io_logs < 48 && pp > 0x1000 && pp < 0x0000800000000000ULL && r != -14) {
            PathBuf pbuf;
            bool icu = false;
            // SMAP: this probe walks the caller's path, so read it through UAccess
            // into kernel memory first (it is a diagnostic, not a user copy).
            if (UAccess::StrNCopyFromUser(pbuf, pp, pbuf.cap) >= 0) {
                for (int k = 0; k < 250 && pbuf[k]; k++)
                    if ((pbuf[k] == 'i' || pbuf[k] == 'I') && (pbuf[k+1] == 'c' || pbuf[k+1] == 'C') && (pbuf[k+2] == 'u' || pbuf[k+2] == 'U')) { icu = true; break; }
            }
            if (icu) {
                s_io_logs++;
                LinuxProcess* lpi = LinuxSyscall::Current();
                SerialLogger::Log("[icuopen] pid="); SerialLogger::LogDec(lpi ? (int)lpi->pid : -1);
                SerialLogger::Log(" nr="); SerialLogger::LogDec((int)nr);
                SerialLogger::Log(" ret="); SerialLogger::LogDec((int)r);
                SerialLogger::Log(" path="); SerialLogger::Log(pbuf);
                uint64_t sb = (nr == 4 || nr == 6) ? a1 : (nr == 262 ? a2 : 0);
                uint32_t st_mode = 0; uint64_t st_size = 0;
                if (r == 0 && sb > 0x1000 && sb < 0x0000800000000000ULL &&
                    UAccess::CopyFromUser(&st_mode, sb + 24, sizeof(st_mode)) == 0 &&
                    UAccess::CopyFromUser(&st_size, sb + 48, sizeof(st_size)) == 0) {
                    SerialLogger::Log(" st_mode=0x"); SerialLogger::LogHex(st_mode);
                    SerialLogger::Log(" st_size="); SerialLogger::LogHex64(st_size);
                }
                SerialLogger::Log("\r\n");
            }
        }
    }
    // firefox's rare early MOZ_CRASH "ICU4CLibrary::Initialize() failed": log
    // every open/fstat/mmap/read of the icu data file (icudt*.dat) with its
    // result, bounded, so the next occurrence shows which step failed.
    if (g_fftrace && (nr == 2 || nr == 257 || nr == 5 || nr == 9 || nr == 0 || nr == 17)) {
        static int s_icu_logs = 0;
        if (s_icu_logs < 60) {
            auto has_icudt = [](const char* s) -> bool {
                if (!s) return false;
                for (int k = 0; k < 250 && s[k]; k++)
                    if (s[k] == 'i' && s[k+1] == 'c' && s[k+2] == 'u' && s[k+3] == 'd' && s[k+4] == 't') return true;
                return false;
            };
            const char* hit = nullptr;
            int fdn = -1;
            PathBuf pbuf;
            if (nr == 2 || nr == 257) {
                uint64_t pp = nr == 2 ? a0 : a1;
                // SMAP: the path is user memory; copy it before has_icudt walks it.
                if (pbuf.ok() && pp > 0x1000 && pp < 0x0000800000000000ULL && r != -14 &&
                    UAccess::StrNCopyFromUser(pbuf, pp, pbuf.cap) >= 0 && has_icudt(pbuf)) hit = "open";
            } else {
                fdn = (nr == 9) ? (int)a4 : (int)a0;
                LinuxProcess* lpi = LinuxSyscall::Current();
                if (lpi && fdn >= 0 && fdn < LINUX_MAX_FDS && lpi->fds[fdn].open && has_icudt(fd_path(&lpi->fds[fdn])))
                    hit = nr == 5 ? "fstat" : nr == 9 ? "mmap" : "read";
            }
            if (hit) {
                s_icu_logs++;
                LinuxProcess* lpi = LinuxSyscall::Current();
                SerialLogger::Log("[fficu] "); SerialLogger::Log(hit);
                SerialLogger::Log(" pid="); SerialLogger::LogDec(lpi ? (int)lpi->pid : -1);
                SerialLogger::Log(" ret="); SerialLogger::LogHex64((uint64_t)r);
                if (nr == 9) {
                    SerialLogger::Log(" len="); SerialLogger::LogHex64(a1);
                    SerialLogger::Log(" prot="); SerialLogger::LogHex((uint32_t)a2);
                    SerialLogger::Log(" flags="); SerialLogger::LogHex((uint32_t)a3);
                    SerialLogger::Log(" off="); SerialLogger::LogHex64(a5);
                    if ((int64_t)r > 0 && (r & 0xFFF) == 0) {   // first 16 bytes of the mapping: the icu data header
                        uint32_t w[4] = {0, 0, 0, 0};
                        if (UAccess::CopyFromUser(w, r, sizeof(w)) == 0) {
                            SerialLogger::Log(" head="); SerialLogger::LogHex(w[0]); SerialLogger::Log(":"); SerialLogger::LogHex(w[1]);
                            SerialLogger::Log(":"); SerialLogger::LogHex(w[2]); SerialLogger::Log(":"); SerialLogger::LogHex(w[3]);
                        }
                    }
                } else if (nr == 5 && r == 0 && a1) {
                    uint64_t st_size = 0;
                    if (UAccess::CopyFromUser(&st_size, a1 + 48, sizeof(st_size)) == 0) {
                        SerialLogger::Log(" st_size="); SerialLogger::LogHex64(st_size);
                    }
                } else if (nr == 0 || nr == 17) {
                    SerialLogger::Log(" count="); SerialLogger::LogHex64(a2);
                }
                SerialLogger::Log("\r\n");
            }
        }
    }
    if (g_sctrace && nr < 512) {
        static uint8_t seen_nr[512];
        static uint8_t seen_err[512][17];     // 17 bytes = 136 errno bits
        static int nlog = 0;
        LinuxProcess* lp = LinuxSyscall::Current();
        int pid = lp ? (int)lp->pid : -1;
        if (!seen_nr[nr] && nlog < 1500) {
            seen_nr[nr] = 1; nlog++;
            SerialLogger::Log("[sc] first nr="); SerialLogger::LogDec((int)nr);
            SerialLogger::Log(" pid="); SerialLogger::LogDec(pid);
            SerialLogger::Log(" a0="); SerialLogger::LogHex64(a0);
            SerialLogger::Log(" a1="); SerialLogger::LogHex64(a1);
            SerialLogger::Log(" a2="); SerialLogger::LogHex64(a2);
            SerialLogger::Log(" ret="); SerialLogger::LogHex64((uint64_t)r);
            SerialLogger::Log("\r\n");
        }
        if (r < 0 && r >= -135) {
            uint32_t e = (uint32_t)(-r);
            if (!(seen_err[nr][e >> 3] & (1u << (e & 7))) && nlog < 1500) {
                seen_err[nr][e >> 3] |= (uint8_t)(1u << (e & 7)); nlog++;
                SerialLogger::Log("[sc] fail nr="); SerialLogger::LogDec((int)nr);
                SerialLogger::Log(" err="); SerialLogger::LogDec((int)e);
                SerialLogger::Log(" pid="); SerialLogger::LogDec(pid);
                SerialLogger::Log(" a0="); SerialLogger::LogHex64(a0);
                SerialLogger::Log(" a1="); SerialLogger::LogHex64(a1);
                SerialLogger::Log(" a2="); SerialLogger::LogHex64(a2);
                // show the path argument of failing path syscalls (the pointer was already
                // dereferenced by the handler, so it is readable).
                {
                    uint64_t pp = 0;
                    switch (nr) {
                        case 2: case 4: case 6: case 21: case 80: case 82: case 83: case 84: case 86:
                        case 87: case 88: case 89: case 90: case 92: case 94: case 132: case 137: pp = a0; break;
                        case 257: case 258: case 259: case 262: case 263: case 264: case 267: case 268:
                        case 269: case 280: case 332: case 437: pp = a1; break;
                        default: break;
                    }
                    if (pp > 0x1000 && e != 14) {
                        // SMAP: a failed path call leaves the argument user memory; read it
                        // through UAccess (a fault here is just a missing path).
                        char pb[100];
                        if (UAccess::StrNCopyFromUser(pb, pp, sizeof(pb)) >= 0) {
                            SerialLogger::Log(" path=\"");
                            SerialLogger::Log(pb);
                            SerialLogger::Log("\"");
                        }
                    }
                }
                SerialLogger::Log("\r\n");
            }
        }
    }
    return r;
}

// a path pointer above user space. the resolver takes such a value for a path that already sits in
// kernel memory (the *at rewrite below makes those), so one that came from the program was read raw:
// any program could take the machine down with stat((char*)1 << 63).
static bool bad_path_ptr(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    uint64_t x = 0, y = 0;
    switch (nr) {
        case 2: case 4: case 6: case 21: case 59: case 76: case 80: case 83: case 84: case 85: case 87: case 89:
        case 90: case 92: case 94: case 132: case 133: case 137: case 161: case 166: case 235: x = a0; break;
        case 82: case 86: case 88: case 155: case 165: x = a0; y = a1; break;
        case 254: case 257: case 258: case 259: case 260: case 261: case 262: case 263: case 267: case 268: case 269:
        case 280: case 322: case 332: case 437: case 439: x = a1; break;
        case 264: case 265: case 316: x = a1; y = a3; break;
        case 266: x = a0; y = a2; break;
        default: return false;
    }
    return x > USER_SPACE_TOP || y > USER_SPACE_TOP;
}

// ENAMETOOLONG for a path that does not fit in the resolver's 256 bytes with the cwd in front. it used
// to be cut there, and the cut name is another file: created, overwritten or removed.
static int64_t long_path(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    uint64_t up[2] = { 0, 0 };
    switch (nr) {
        case 2: case 4: case 6: case 21: case 59: case 76: case 80: case 83: case 84: case 85: case 87: case 89:
        case 90: case 92: case 94: case 132: case 133: case 137: case 235: up[0] = a0; break;
        case 82: case 86: up[0] = a0; up[1] = a1; break;
        case 88: up[0] = a1; break;
        case 254: case 257: case 258: case 259: case 260: case 261: case 262: case 263: case 267: case 268: case 269:
        case 280: case 332: case 437: case 439: up[0] = a1; break;
        case 264: case 265: case 316: up[0] = a1; up[1] = a3; break;
        case 266: up[0] = a2; break;
        default: return 0;
    }
    char small[512];
    HeapPath big;
    for (int k = 0; k < 2; k++) {
        if (up[k] <= 0x1000 || up[k] > USER_SPACE_TOP) continue;
        int64_t n = UAccess::StrNCopyFromUser(small, up[k], (int)sizeof(small));
        if (n < 0) continue;
        const char* s = small;
        if (n >= (int64_t)sizeof(small) - 1) {
            if (!big.alloc(4097)) return -12;
            n = UAccess::StrNCopyFromUser(big, up[k], big.cap);
            if (n < 0) continue;
            s = big;
        }
        if (n >= KVFS_MAX_PATH) return -36;
        int comp = 0;
        for (int64_t i = 0; i <= n; i++) {
            if (s[i] == '/' || s[i] == 0) {
                if (comp > 255) return -36;
                comp = 0;
            } else comp++;
        }
        int64_t total = n;
        if (s[0] != '/' && s[0]) {
            LinuxProcess* p = LinuxSyscall::Current();
            int c = 0;
            while (p && p->cwd[c]) c++;
            total += c + 1;
        }
        if (total >= KVFS_MAX_PATH) return -36;
    }
    return 0;
}

static int64_t SyscallEntryX64Inner(uint64_t nr,
                                    uint64_t a0, uint64_t a1,
                                    uint64_t a2, uint64_t a3,
                                    uint64_t a4, uint64_t a5) {
    // /mnt/<label> served by an LKL server, and /dev/klkl (linux/klkl_mount.cpp).
    // one load when nothing is mounted; open / ioctl / close always look, so the
    // server can reach /dev/klkl before its first mount.
    if (nr == 2 || nr == 257 || nr == 16 || nr == 3 || LinuxSyscall::KlklLive()) {
        HAL::EnableInterrupts();
        int64_t kr = 0;
        bool took = LinuxSyscall::KlklX64(nr, a0, a1, a2, a3, a4, a5, &kr);
        HAL::DisableInterrupts();
        if (took) return kr;
    }
    // a5 is the user's real r9 (the frame handler reads it straight from the
    // InterruptFrame). only mmap (below) needs it - the 6th arg is its file
    // offset; everything else ignores it.

    // [exec] kurono.sctrace: show the argv of every execve (first 6 words, 120 chars each).
    // this runs BEFORE the handler, so path and argv are still the caller's user memory.
    if (g_sctrace && nr == 59 && a1 > 0x1000) {
        static int nex = 0;
        if (nex < 40) {
            uint64_t av[6] = {0, 0, 0, 0, 0, 0};
            if (UAccess::CopyFromUser(av, a1, sizeof(av)) == 0) {
                nex++;
                SerialLogger::Log("[exec] ");
                if (a0 > 0x1000) {
                    char pth[82];
                    if (UAccess::StrNCopyFromUser(pth, a0, sizeof(pth)) >= 0) SerialLogger::Log(pth);
                }
                for (int w = 0; w < 6 && av[w]; w++) {
                    SerialLogger::Log(" | ");
                    char s[162];
                    if (UAccess::StrNCopyFromUser(s, av[w], sizeof(s)) >= 0) {
                        for (int k = 0; s[k]; k++) if (s[k] == '\n') s[k] = ' ';
                        SerialLogger::Log(s);
                    }
                }
                SerialLogger::Log("\r\n");
            }
        }
    }
    // dirfd-relative *at() calls are rewritten to an AT_FDCWD call on the dirfd's own path. the
    // rewritten path lives in this call's stack frame, not in a shared static buffer, since another
    // cpu could overwrite it while the call is blocked. the user path is copied with the uaccess
    // primitive, so a bad pointer gives EFAULT, not a kernel fault.
    if (bad_path_ptr(nr, a0, a1, a2, a3)) return -14;
    HeapPath at_final;
    if ((nr == 257 || nr == 258 || nr == 259 || nr == 260 || nr == 262 || nr == 263 || nr == 267 ||
         nr == 268 || nr == 269 || nr == 261 || nr == 280 || nr == 332 || nr == 437) && (int)a0 != -100 && a1 > 0x1000) {
        LinuxProcess* ld = LinuxSyscall::Current();
        int dfd = (int)a0;
        if (ld && dfd >= 0 && dfd < LINUX_MAX_FDS && ld->fds[dfd].open && fd_path(&ld->fds[dfd])[0]) {
            char rel_small[512];
            HeapPath rel_big;
            int64_t rl = UAccess::StrNCopyFromUser(rel_small, a1, (int)sizeof(rel_small));
            const char* rel = rel_small;
            if (rl >= (int64_t)sizeof(rel_small) - 1) {
                if (!rel_big.alloc(4097)) return -12;
                rl = UAccess::StrNCopyFromUser(rel_big, a1, rel_big.cap);
                rel = rel_big;
            }
            if (rl < 0) return -14;
            if (rl >= KVFS_MAX_PATH) return -36;
            uint64_t atfl = 0;
            if (nr == 332) atfl = a2;
            else if (nr == 262) atfl = a3;
            const bool at_empty = rel[0] == 0 && (atfl & 0x1000) != 0;
            if (!at_empty && rel[0] != '/') {
                const char* base = fd_path(&ld->fds[dfd]);
                int bl = 0; while (base[bl]) bl++;
                if (bl >= KVFS_MAX_PATH) return -36;
                char final_small[512];
                char* b = final_small;
                bool need = (bl + 1 + (int)rl + 1) > (int)sizeof(final_small);
                if (need) {
                    if (!at_final.alloc(KVFS_MAX_PATH)) return -12;
                    b = at_final;
                }
                int n = 0;
                for (; n < bl; n++) b[n] = base[n];
                if (rel[0] && (n == 0 || b[n - 1] != '/')) b[n++] = '/';
                if (n + (int)rl >= KVFS_MAX_PATH) return -36;
                for (int k = 0; k < (int)rl; k++) b[n++] = rel[k];
                b[n] = 0;
                a1 = (uint64_t)(uintptr_t)b;
                a0 = (uint64_t)(int64_t)-100;
            }
        }
    }

    // faccessat with a relative path and a dirfd that names nothing is EBADF, not
    // a lookup from the cwd
    if (nr == 269 && (int)a0 != -100 && a1 > 0x1000) {
        LinuxProcess* ld = LinuxSyscall::Current();
        char c0 = 0;
        if (ld && UAccess::CopyFromUser(&c0, a1, 1) == 0 && c0 && c0 != '/' &&
            ((int)a0 < 0 || (int)a0 >= LINUX_MAX_FDS || !ld->fds[(int)a0].open)) return -9;
    }

    // the calls whose directory fds are not (dirfd=a0, path=a1): both ends of rename and
    // link, and symlink's. they took every relative path from the cwd, whatever the fd.
    HeapPath at_two[2];
    if (nr == 264 || nr == 316 || nr == 265 || nr == 266 || nr == 439) {
        LinuxProcess* ld = LinuxSyscall::Current();
        uint64_t* pair[2][2] = { { &a0, &a1 }, { &a2, &a3 } };
        if (nr == 266) { pair[0][0] = &a1; pair[0][1] = &a2; }
        int np = (nr == 266 || nr == 439) ? 1 : 2;
        for (int k = 0; ld && k < np; k++) {
            int dfd = (int)*pair[k][0];
            uint64_t up = *pair[k][1];
            if (dfd == -100 || up <= 0x1000) continue;
            HeapPath rel;
            if (!rel.alloc(4097)) return -12;
            int64_t rl = UAccess::StrNCopyFromUser(rel, up, 4097);
            if (rl < 0) return -14;
            if (rl >= KVFS_MAX_PATH) return -36;
            if (rel[0] == '/' || !rel[0]) continue;
            if (dfd < 0 || dfd >= LINUX_MAX_FDS || !ld->fds[dfd].open) return -9;
            const char* base = fd_path(&ld->fds[dfd]);
            if (!base[0]) return -20;
            if (!at_two[k].alloc(KVFS_MAX_PATH)) return -12;
            char* b = at_two[k]; int n = 0;
            int bl = 0; while (base[bl]) bl++;
            if (bl >= KVFS_MAX_PATH) return -36;
            while (n < bl) { b[n] = base[n]; n++; }
            if (n == 0 || b[n - 1] != '/') b[n++] = '/';
            if (n + (int)rl >= KVFS_MAX_PATH) return -36;
            for (int q = 0; q < (int)rl; q++) b[n++] = rel[q];
            b[n] = 0;
            *pair[k][1] = (uint64_t)(uintptr_t)b;
            *pair[k][0] = (uint64_t)(int64_t)-100;
        }
    }

    if (int64_t pr = long_path(nr, a0, a1, a2, a3)) return pr;

    if (nr == 270 || nr == 271 || nr == 281 || nr == 441 || nr == 232 || nr == 7 || nr == 23) {
        LinuxProcess* mw = LinuxSyscall::Current();
        if (mw && !lsx::MaskedWaitInner(mw)) {
            uint64_t um = nr == 271 ? a3 : (nr == 281 || nr == 441) ? a4 : 0;
            if (nr == 270 && a5 && UAccess::CopyFromUser(&um, a5, sizeof(um)) != 0) return -14;
            if (um || lsx::MaskedWaitResumes(mw)) {
                uint64_t old = 0;
                if (!lsx::MaskedWaitBegin(mw, um, &old)) return -14;
                int64_t r = SyscallEntryX64Inner(nr, a0, a1, a2, a3, a4, a5);
                lsx::MaskedWaitEnd(mw, old, r);
                return r;
            }
        }
    }

    // [ffmain] record the main thread's syscalls (see ff_main_ring_dump).
    {
        LinuxProcess* lpm = LinuxSyscall::Current();
        if (lpm && lpm->pid == 100) {
            g_ffm_ring[g_ffm_head & 31] = { (uint32_t)nr, a0, a1, a2 };
            g_ffm_head++;
        }
    }

    // traces the firefox worker tasks (kurono pids 100..139) to find where the paint stalls.
    // getpid() is the tgid, not the task pid. the last nr of a blocked thread shows what it waits in.
    // remove it before committing.
    {
        LinuxProcess* cpff = LinuxSyscall::Current();
        // disabled. its serial output cost about 52 thousand lines per boot, and the delay it adds
        // hides timing races.
        if (false && cpff && cpff->pid >= 100 && cpff->pid < 140) {
            int fpid = cpff->pid;
            if (nr == 202) {   // [ftx] futex op + uaddr per thread (capped) - who waits, who wakes
                static int nftx = 0;
                if (nftx < 12000) {
                    nftx++;
                    SerialLogger::Log("[ftx "); SerialLogger::LogDec(fpid);
                    SerialLogger::Log("] op="); SerialLogger::LogDec((int)(a1 & 0x7F));
                    SerialLogger::Log(" ua="); SerialLogger::LogHex((uint32_t)(uintptr_t)a0);
                    SerialLogger::Log("\r\n");
                }
            } else if (nr == 20 && fpid == 100 && a2 > 0 && a1) {
                // [wvx] dump the looping main's writev content (the gecko log
                // line it repeats) - names the failing/retried operation = the stall
                // root. read the iovecs directly here (where writev=20 is seen).
                static int wvx = 0;
                if (wvx < 240) {
                    struct IOVx { uint64_t base; uint64_t len; };
                    // SMAP: the iovec array and its buffers are user memory; bounce each.
                    for (uint64_t iv = 0; iv < a2 && iv < 3; iv++) {
                        struct IOVx v = {0, 0};
                        if (UAccess::CopyFromUser(&v, a1 + iv * sizeof(IOVx), sizeof(v)) != 0) break;
                        uint64_t L = v.len; if (L > 120) L = 120;
                        if (!v.base || L == 0) continue;
                        char bounce[120];
                        if (UAccess::CopyFromUser(bounce, v.base, L) != 0) continue;
                        wvx++;
                        SerialLogger::Log("[wvx] fd="); SerialLogger::LogDec((int)a0);
                        SerialLogger::Log(" :");
                        for (uint64_t k = 0; k < L; k++) {
                            char c = bounce[k];
                            char s[2] = { (c == '\n' ? ' ' : (c >= 32 && c < 127) ? c : '.'), 0 };
                            SerialLogger::Log(s);
                        }
                        SerialLogger::Log("\r\n");
                    }
                }
            } else if (nr == 1 && (int)a0 == 2 && a1 && a2 > 0) {
                // [wr2] plain write(2, ...) capture - rust panic messages
                // bypass writev, so the crash reason never hit the serial. debug.
                static int wr2 = 0;
                if (wr2 < 400) {
                    uint64_t L = a2; if (L > 160) L = 160;
                    // SMAP: the written buffer is user memory; bounce it.
                    char bounce[160];
                    if (UAccess::CopyFromUser(bounce, a1, L) == 0) {
                        wr2++;
                        SerialLogger::Log("[wr2 "); SerialLogger::LogDec(fpid);
                        SerialLogger::Log("] :");
                        for (uint64_t k = 0; k < L; k++) {
                            char c = bounce[k];
                            char s[2] = { (c == '\n' ? ' ' : (c >= 32 && c < 127) ? c : '.'), 0 };
                            SerialLogger::Log(s);
                        }
                        SerialLogger::Log("\r\n");
                    }
                }
            } else {
                static uint64_t lastff[140] = {0};
                static int nff = 0;
                if (nr != lastff[fpid] && nff < 40000) {
                    lastff[fpid] = nr;
                    SerialLogger::Log("[ff "); SerialLogger::LogDec(fpid);
                    SerialLogger::Log("@"); SerialLogger::LogDec((int)SMP::CpuIndex());  // which core
                    SerialLogger::Log("] "); SerialLogger::LogDec((int)nr);
                    SerialLogger::Log("\r\n"); nff++;
                }
            }
        }
    }

    // Direct x86_64 syscalls that need full 64-bit args or special
    // handling and have no i386 equivalent we can route to.
    switch (nr) {
        case 8:   // lseek(fd, offset, whence): full 64-bit offset and resulting offset
            return linux_lseek64_impl((int)a0, (int64_t)a1, (uint32_t)a2);
        case 9: {  // mmap(addr, len, prot, flags, fd, offset)
            // route straight to sys_mmap with the full 64-bit file offset (a5 =
            // r9). the i386 path maps x64 mmap -> old_mmap and passes offset 0,
            // which breaks file-backed mmap of .so segments at non-zero offsets - 
            // exactly what musl's dynamic linker does for every library.
            return LinuxSyscall::sys_mmap(a0, a1, (uint32_t)a2, (uint32_t)a3,
                                          (int)a4, a5);
        }
        case 158: {  // arch_prctl(int code, unsigned long addr)
            // Used by musl to install TLS via FS base.
            // ARCH_SET_FS=0x1002, ARCH_SET_GS=0x1001,
            // ARCH_GET_FS=0x1003, ARCH_GET_GS=0x1004.
            constexpr uint32_t MSR_FS_BASE = 0xC0000100;
            // setting the gs base must not write the active gs register. on the syscall fast path,
            // swapgs already moved the per-cpu pointer into active gs, so writing it directly
            // would lose the per-cpu pointer. store it on the task instead.
            constexpr uint32_t MSR_KERNEL_GS_BASE = 0xC0000102;
            auto wrmsr = [](uint32_t msr, uint64_t v) {
                uint32_t lo = (uint32_t)v, hi = (uint32_t)(v >> 32);
                asm volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
            };
            auto rdmsr = [](uint32_t msr) -> uint64_t {
                uint32_t lo, hi;
                asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
                return ((uint64_t)hi << 32) | lo;
            };
            Process* apt = Scheduler::GetCurrentProcess();
            // a base that is no address faults in the wrmsr, in ring 0
            if (((uint32_t)a0 == 0x1001 || (uint32_t)a0 == 0x1002) && a1 > USER_SPACE_TOP) return -1;   // EPERM, as linux
            switch ((uint32_t)a0) {
                case 0x1002:
                    wrmsr(MSR_FS_BASE, a1);
                    if (apt) apt->fs_base = a1;   // keep the saved copy in sync
                    return 0;
                case 0x1001:
                    if (apt) apt->gs_base = a1;                 // restored on switch-in
                    wrmsr(MSR_KERNEL_GS_BASE, a1);              // effective on syscall exit
                    return 0;
                case 0x1003: {
                    uint64_t v = apt ? apt->fs_base : rdmsr(MSR_FS_BASE);
                    // the base goes to a user pointer, so it is validated and copied through uaccess, never a raw
                    // ring-0 store. a kernel-only or PROT_READ target must give -EFAULT, not 0, as getrandom does.
                    // n == 0 is legal and means just tell me, linux stores nothing.
                    if (a1 && UAccess::CopyToUser(a1, &v, sizeof(v)) != 0) return -14;
                    return 0;
                }
                case 0x1004: {
                    // the live user gs base lives on the task (KERNEL_GS_BASE holds
                    // it only between entry and exit swapgs).
                    uint64_t v = apt ? apt->gs_base : 0;
                    if (a1 && UAccess::CopyToUser(a1, &v, sizeof(v)) != 0) return -14;
                    return 0;
                }
            }
            return -22;  // -EINVAL
        }
        case 218: {  // set_tid_address(int* tidptr)
            // this must record the clear-on-exit pointer and return the calling thread's real tid. a
            // constant 1 made musl's main thread adopt tid 1. the call goes to the i386 handler, which
            // returns the live task pid.
            return LinuxSyscall::Dispatch(LSYS_SET_TID_ADDRESS, a0, 0, 0, 0, 0);
        }
        case 318: {  // getrandom(void* buf, size_t buflen, uint flags)
            // chacha20 crng seeded from rdseed or rdrand (see crng_fill above); the bytes go
            // out through CopyToUser, which validates a kernel or unmapped buf instead of
            // writing straight through.
            uint64_t n = (uint64_t)a1;
            if (n == 0) return 0;
            if (!a0) return -14;                       // -EFAULT
            if (n > 33554431ull) n = 33554431ull;      // linux's per-call cap
            uint8_t kb[256];
            uint64_t off = 0;
            while (off < n) {
                uint64_t take = n - off; if (take > sizeof(kb)) take = sizeof(kb);
                crng_fill(kb, take);
                if (UAccess::CopyToUser(a0 + off, kb, take) != 0) {
                    off = off ? off : (uint64_t)-14;
                    break;
                }
                off += take;
            }
            for (unsigned i = 0; i < sizeof(kb); i++) ((volatile uint8_t*)kb)[i] = 0;
            return (int64_t)off;
        }
        case 89: {  // readlink(path, buf, bufsiz)
            // shared resolver: /proc/self/exe, /proc/self/fd/N, kvfs symlinks, and
            // EINVAL-for-existing-non-symlink (so musl realpath's component walk
            // doesn't abort). readlink does NOT nul-terminate.
            const char* path = (const char*)(uintptr_t)a0;
            char*       buf  = (char*)(uintptr_t)a1;
            int         bufsiz = (int)a2;
            if (!path || !buf || bufsiz <= 0) return -22;  // -EINVAL
            return (int64_t)LinuxSyscall::ReadlinkUser(path, buf, bufsiz);   // dst checked
        }
        case 267: {  // readlinkat(dirfd, path, buf, bufsiz)
            // musl's readlink() routes here (dirfd=AT_FDCWD); resolve identically.
            const char* path = (const char*)(uintptr_t)a1;
            char*       buf  = (char*)(uintptr_t)a2;
            int         bufsiz = (int)a3;
            if (!path || !buf || bufsiz <= 0) return -22;  // -EINVAL
            return (int64_t)LinuxSyscall::ReadlinkUser(path, buf, bufsiz);   // dst checked
        }
        case 257: {  // openat: ignore dirfd if AT_FDCWD, route to open.
            if ((int)a0 == -100 /* AT_FDCWD */) {
                // pass the pathname pointer (a1) full-width - it may live
                // above 4gb in a pie process
                return LinuxSyscall::Dispatch(5 /* open */,
                    a1, a2, a3, 0, 0);
            }
            return -38;
        }
        // rename family - all normalize to Dispatch(LSYS_RENAMEAT2, _, oldpath,
        // _, newpath, _) so the single KVFS-move handler serves every variant.
        // musl's rename() picks whichever the kernel advertises; without these
        // two, rename(82)/renameat(264) hit ENOSYS and firefox's atomic writes
        // fail.
        case 82:  // rename(oldpath, newpath): a0=old, a1=new
            return LinuxSyscall::Dispatch(316 /*LSYS_RENAMEAT2*/, 0, a0, 0, a1, 0);
        case 264: // renameat(oldfd, oldpath, newfd, newpath): a1=old, a3=new
            return LinuxSyscall::Dispatch(316 /*LSYS_RENAMEAT2*/, 0, a1, 0, a3, 0);   // both paths are absolute by now
        // link/symlink: the old non-at forms. firefox's profile lock calls
        // link(); without these it got ENOSYS and never got past startup.
        // linkat handler reads old=ecx, new=esi; symlinkat target=ebx, link=edx.
        case 95: {  // umask(mask): per process, applied to new files and dirs
            return LinuxSyscall::Umask((uint32_t)a0);
        }
        case 93:  // fchown(fd, uid, gid): stores uid/gid on mounted ext4 files / kvfs
            return LinuxSyscall::Dispatch(LSYS_FCHOWN, a0, a1, a2, 0, 0);
        case 259: // mknodat(dirfd, path, mode, dev): the path is absolute by now
            return LinuxSyscall::Dispatch(LSYS_MKNOD, a1, a2, a3, 0, 0);
        case 98:    // getrusage(who, struct rusage*): real cpu times
            return (int32_t)plim::getrusage(LinuxSyscall::Current(), (int)a0, a1);
        case 273:   // set_robust_list
            return plim::set_robust_list(LinuxSyscall::Current(), a0, a1);
        case 274:   // get_robust_list
            return plim::get_robust_list(LinuxSyscall::Current(), (int)a0, a1, a2);
        case 86:  // link(oldpath, newpath)
            return LinuxSyscall::Dispatch(LSYS_LINKAT, 0, a0, 0, a1, 0);
        case 88:  // symlink(target, linkpath)
            return LinuxSyscall::Dispatch(LSYS_SYMLINKAT, a0, 0, a1, 0, 0);
        case 19: {   // readv(fd, iovec*, iovcnt) - no i386 equivalent in the
            // readv passes the iovec pointer full width in case it lives above 4gb, and allows
            // interrupts for filesystem reads. a blocking readv now waits, because musl reads
            // files with it and a false end-of-file broke pipes.
            HAL::EnableInterrupts();
            int64_t r = LinuxSyscall::Dispatch(LSYS_READV_X64, a0, a1, a2, 0, 0);
            HAL::DisableInterrupts();
            return r;
        }
        case 35: {  // nanosleep - real amd64 timespec + linux-model semantics
            // sub-millisecond sleeps yield the cpu to a ready sibling instead of sleeping, which
            // would oversleep a spin backoff. longer sleeps deschedule and park. parking under the
            // big lock is safe because exit releases it before returning.
            struct Ts64 { int64_t sec; int64_t nsec; };
            Ts64 ts;
            // the timespec is copied with uaccess, so an unmapped pointer gives EFAULT, not a kernel page
            // fault. the second 64-bit field is read correctly.
            if (!a0 || UAccess::CopyFromUser(&ts, a0, sizeof(ts)) != 0) return -14;
            uint64_t ms = 0;
            int verr = LinuxSyscall::TimespecToMs(ts.sec, ts.nsec, &ms);
            if (verr) return verr;   // -EINVAL for a bad tv_nsec / negative tv_sec
            if (ms == 0) return LinuxSyscall::Dispatch(LSYS_SCHED_YIELD, 0, 0, 0, 0, 0);
            return LinuxSyscall::SleepMs64(ms, a1, 16);   // rem is a timespec64
        }
        case 230: {  // clock_nanosleep(clockid, flags, req, rem): ABSTIME
            // converts to relative, then the same yield/park split as 35.
            struct Ts64c { int64_t sec; int64_t nsec; };
            Ts64c ts;
            if (!a2 || UAccess::CopyFromUser(&ts, a2, sizeof(ts)) != 0) return -14;
            uint64_t want_ms = 0;
            int verr = LinuxSyscall::TimespecToMs(ts.sec, ts.nsec, &want_ms);
            if (verr) return verr;
            uint64_t ms;
            bool abstime = (a1 & 1) != 0;   // TIMER_ABSTIME
            if (abstime) {
                // the "now" must match the clock userspace computed the absolute target from:
                // REALTIME (clockid 0) targets are epoch ms (vdso base + tsc), monotonic targets are GetRealMs64.
                uint64_t now = (a0 == 0)
                    ? TimeManager::RealtimeBaseSeconds() * 1000ull + Timer::GetRealMs64()
                    : Timer::GetRealMs64();
                ms = want_ms > now ? want_ms - now : 0;
            } else {
                ms = want_ms;
            }
            if (ms == 0) return LinuxSyscall::Dispatch(LSYS_SCHED_YIELD, 0, 0, 0, 0, 0);
            // ABSTIME leaves rem untouched, relative mode reports the remaining
            // time there on a signal wake.
            return LinuxSyscall::SleepMs64(ms, abstime ? 0 : a3, abstime ? 0 : 16);
        }
        // the stat family must not use the i386 handlers, which fill the 32-bit layout. an
        // x86-64 binary expects the 64-bit one, so call the 64-bit handlers directly and
        // allow interrupts.
        case 4: {    // stat(const char* path, struct stat* statbuf)
            HAL::EnableInterrupts();
            int64_t r = LinuxSyscall::sys_stat64(a0, a1);
            HAL::DisableInterrupts();
            return r;
        }
        case 5: {    // fstat(int fd, struct stat* statbuf)
            HAL::EnableInterrupts();
            int64_t r = LinuxSyscall::sys_fstat64((int)a0, a1);
            HAL::DisableInterrupts();
            return r;
        }
        case 6: {    // lstat(const char* path, struct stat* statbuf)
            // kvfs has symlinks: report the link itself
            HAL::EnableInterrupts();
            int64_t r = LinuxSyscall::sys_lstat64(a0, a1);
            HAL::DisableInterrupts();
            return r;
        }
        case 262: {  // newfstatat(int dirfd, const char* path,
                     //            struct stat* statbuf, int flags)
            HAL::EnableInterrupts();
            int64_t r = LinuxSyscall::sys_fstatat64((int)a0, a1, a2, (int)a3);
            HAL::DisableInterrupts();
            return r;
        }
        // statx (332) falls through to the kNrMap translation, which gives LSYS_STATX.
        case 302: {  // prlimit64(pid, resource, new, old): the i386 handler fills 64-bit rlims
            // for the old pointer; the fail-soft ENOSYS made runtimes (bun) guess.
            return LinuxSyscall::Dispatch(LSYS_PRLIMIT64, a0, a1, a2, a3, a4);
        }
        case 63: {   // uname: the shared i386 handler says "i686"; an x64 caller must see x86_64
            int64_t r = LinuxSyscall::Dispatch(LSYS_UNAME, a0, 0, 0, 0, 0);
            if (r == 0) {
                static const char m[] = "x86_64";
                if (UAccess::CopyToUser(a0 + __builtin_offsetof(LinuxUtsname, machine), m, sizeof(m)) != 0) return -14;
            }
            return r;
        }
        // time(2) and gettimeofday(2) use the same source as clock_gettime REALTIME.
        // static glibc programs started without a vdso, such as busybox sh and its applets,
        // read the clock through them.
        case 201: {  // time(time_t* tloc)
            uint64_t ms = TimeManager::RealtimeBaseSeconds() * 1000ull + Timer::GetRealMs64();
            int64_t t = (int64_t)(ms / 1000ull);
            if (a0 && UAccess::CopyToUser(a0, &t, sizeof(t)) != 0) return -14;
            return t;
        }
        case 96: {   // gettimeofday(struct timeval* tv, struct timezone* tz)
            uint64_t ms = TimeManager::RealtimeBaseSeconds() * 1000ull + Timer::GetRealMs64();
            if (a0) {
                int64_t tv[2] = { (int64_t)(ms / 1000ull), (int64_t)((ms % 1000ull) * 1000ull) };
                if (UAccess::CopyToUser(a0, tv, sizeof(tv)) != 0) return -14;
            }
            if (a1) {
                int32_t tz[2] = { 0, 0 };
                if (UAccess::CopyToUser(a1, tz, sizeof(tz)) != 0) return -14;
            }
            return 0;
        }
        case 99: {   // sysinfo(struct sysinfo*): the LP64 layout has 8-byte fields; the shared i386
            // handler wrote 4-byte fields so totalram read back as 0 and every runtime that sizes
            // its heap from ram (bun/jsc: ramSize()) believed the machine had no memory and
            // garbage collected non-stop.
            if (!a0 || !UAccess::AccessOk(a0, 112)) return -14;
            uint64_t si[14];
            for (int i = 0; i < 14; i++) si[i] = 0;
            uint64_t total = PMM::GetTotalMemory();   // usable ram, the same figure /proc/meminfo reports (GetPhysTop included the pci hole)
            uint64_t freeb = PMM::GetFreeMemory();
            if (total > 0x4000000000ull) total = 0x4000000000ull;
            if (freeb > total) freeb = total;
            si[0] = Timer::GetRealMs64() / 1000;      // uptime
            si[4] = total;                            // totalram, mem_unit = 1
            si[5] = freeb;                            // freeram
            si[6] = linux_shm_total_bytes();          // sharedram: live memfd objects
            *(uint16_t*)&si[10] = (uint16_t)LinuxSyscall::ActiveProcessCount();   // procs
            *(uint32_t*)&si[13] = 1;                  // mem_unit
            if (UAccess::CopyToUser(a0, si, sizeof(si)) != 0) return -14;   // SMAP
            return 0;
        }
        // small wrappers over existing handlers
        case 213: {  // epoll_create(size): size is not flags, so create1 gets flags 0
            if ((int)a0 <= 0) return -22;  // -EINVAL
            return LinuxSyscall::Dispatch(LSYS_EPOLL_CREATE1, 0, 0, 0, 0, 0);
        }
        case 76: {  // truncate(path, length): open o_wronly, ftruncate the full 64-bit length, close
            int fd = (int)LinuxSyscall::Dispatch(LSYS_OPEN, a0, 1 /* O_WRONLY */, 0, 0, 0);
            if (fd < 0) return fd;
            int64_t r = LinuxSyscall::Dispatch(LSYS_FTRUNCATE, (uint64_t)fd, a1, 0, 0, 0);
            LinuxSyscall::Dispatch(LSYS_CLOSE, (uint64_t)fd, 0, 0, 0, 0);
            return r;
        }
        case 322:   // execveat
            return LinuxSyscall::sys_execveat((int)a0, a1, a2, a3, (uint32_t)a4);
        case 81: {  // fchdir(fd): chdir through the fd's stored path
            LinuxProcess* lp = LinuxSyscall::Current();
            int fd = (int)a0;
            if (!lp || fd < 0 || fd >= LINUX_MAX_FDS || !lp->fds[fd].open) return -9;  // -EBADF
            if (lp->fds[fd].type != LFD_KVFS && lp->fds[fd].type != LFD_EXT4) return -20;  // -ENOTDIR
            if (!fd_path(&lp->fds[fd])[0]) return -20;  // -ENOTDIR
            return LinuxSyscall::Dispatch(LSYS_CHDIR, (uint64_t)(uintptr_t)fd_path(&lp->fds[fd]), 0, 0, 0, 0);
        }
        case 260: {  // fchownat(dirfd, path, uid, gid, flags): chown logic on the path arg
            return LinuxSyscall::Dispatch(LSYS_CHOWN_PATH, a1, a2, a3, 0, 0);
        }
        // a custom syscall number for the user driver framework. a ring-3 driver calls through
        // it, and the kernel proxy performs or queues the privileged operation. the number
        // sits outside the linux syscall space.
        case 0x4B554446: {
            HAL::EnableInterrupts();
            int64_t r = UDF::Call((uint32_t)a0, a1, a2, a3, a4);
            HAL::DisableInterrupts();
            return r;
        }
        // SYS_KAUD_CALL ("KAUD"): the ring-3 audio daemon (kurono.r3audio=1)
        // hands its mixed output to the kernel mixer through here. Only the pid
        // the boot runner spawned is accepted; see drivers/audio_r3.h.
        case 0x4B415544: {
            HAL::EnableInterrupts();
            Process* cur = Scheduler::GetCurrentProcess();
            int64_t r = R3Audio::Call(cur ? cur->address_space : 0ull, (uint32_t)a0, a1, a2);
            HAL::DisableInterrupts();
            return r;
        }
        // SYS_KWP_CALL ("KWPC"): the ring-3 live wallpaper daemon (kwallpaperd)
        // registers its frame rings and reads what to play. only the pid the
        // supervisor spawned is accepted; see ui/live_wallpaper.h.
        case 0x4B575043: {
            HAL::EnableInterrupts();
            Process* cur = Scheduler::GetCurrentProcess();
            int64_t r = LiveWP::Call(cur, (uint32_t)a0, a1, a2, a3, a4);
            HAL::DisableInterrupts();
            return r;
        }
        // "KVCP": a guest cpu's thread runs its guest (virt/vcpu_run.cpp). only the
        // program the vm host started may call it.
        case 0x4B564350: {
            HAL::EnableInterrupts();
            int64_t r = Hypervisor::VcpuCall(Scheduler::GetCurrentProcess(), (uint32_t)a0, a1);
            HAL::DisableInterrupts();
            return r;
        }
        // a custom syscall number for the kernel half of the driver compatibility layer. an
        // untrusted container reaches hardware only through it, with scalars only and data
        // moved in broker-owned frames.
        case 0x4B4C4442: {
            HAL::EnableInterrupts();
            Process* cur = Scheduler::GetCurrentProcess();
            int64_t r = KldBroker::Call(cur, (uint32_t)a0, a1, a2, a3, a4);
            HAL::DisableInterrupts();
            return r;
        }
    }

    if (find_stub_ok(nr)) {
        return 0;
    }

    // eventfd(initval) and signalfd(fd, mask, size) have no flags word: the
    // register the shared *2/*4 handler reads as flags is leftover junk that
    // could set O_CLOEXEC / O_NONBLOCK by accident.
    if (nr == 284) a1 = 0;
    if (nr == 282) a3 = 0;

    uint32_t i386_nr = 0;
    if (!translate_nr(nr, &i386_nr)) {
        // a rate-limited, strace-style trace of the unimplemented amd64 number.
        LinuxSyscall::LogEnosys(nr, nullptr);
        return -38;  // -ENOSYS
    }

    // SYSCALL enters with IF masked via SFMASK so the stub can safely switch
    // off the user stack. Once we're in C on the kernel stack, allow timer
    // IRQs and GUI pumping during longer syscall work.
    HAL::EnableInterrupts();
    // pass arg registers untruncated; a >4gb user pointer must survive, and
    // keep the result 64-bit so a high mmap address is not mangled
    int64_t r = LinuxSyscall::Dispatch(
        i386_nr,
        a0,
        a1,
        a2,
        a3,
        a4
    );

    // exit and exit_group run through the normal dispatcher. the dispatcher switches to a
    // sibling thread if one is ready, or marks the process for teardown. killing all
    // siblings directly from a thread crashed pthreads.

    HAL::DisableInterrupts();
    return (int64_t)r;
}
