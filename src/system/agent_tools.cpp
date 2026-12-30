// agent tools: seed the linux-visible command tree.
//
// Two kinds of names live in /system/bin.
//   - busybox applets, as symlinks to /system/bin/busybox. busybox's shell is built with
//     standalone applet support, but most applets (cat, grep, dmesg) re-exec
//     /proc/self/exe, which needs procfs to expose a real exe symlink. the symlinks make
//     them work from any shell, not just busybox's.
//   - kurono shell commands with no busybox equivalent (ksys, kdrv, kinit, audio, gpu...),
//     as symlinks to ksh-run, which drives /dev/kshell.
// plus ksh-run itself, kcmd, and a real bash when this build embeds one.
#include "agent_tools.h"
#include "../fs/kvfs.h"
#include "../drivers/serial.h"
#include "../userprogs/embedded_userprogs.h"
#include "claude_host.h"     // EnsureCaBundle: curl and git-remote-https verify against it

namespace {

// every applet this busybox build reports (`busybox --list`), space separated.
const char kApplets[] =
    "[ [[ acpid adjtimex ar arch arp arping ascii ash awk base64 basename bc "
    "blkdiscard blockdev brctl bunzip2 busybox bzcat bzip2 cal cat chgrp chmod "
    "chown chroot chvt clear cmp cp cpio crc32 crond crontab cttyhack cut date "
    "dc dd deallocvt depmod devmem df diff dirname dmesg dnsdomainname dos2unix "
    "dpkg dpkg-deb du dumpkmap dumpleases echo ed egrep env expand expr factor "
    "fallocate false fatattr fdisk fgrep find findfs fold free freeramdisk "
    "fsfreeze fstrim ftpget ftpput getfattr getopt getty grep groups gunzip gzip "
    "halt head hexdump hostid hostname httpd hwclock i2cdetect i2cdump i2cget "
    "i2cset i2ctransfer id ifconfig ifdown ifup init insmod install ionice ip "
    "ipcalc kill killall klogd last less link linux32 linux64 linuxrc ln "
    "loadfont loadkmap logger login logname logread losetup ls lsmod lsscsi "
    "lzcat lzma lzop md5sum mdev microcom mim mkdir mkdosfs mke2fs mkfifo mknod "
    "mkpasswd mkswap mktemp modinfo modprobe more mount mt mv nameif nbd-client "
    "nc netstat nl nologin nproc nsenter nslookup nuke od openvt partprobe "
    "passwd paste patch pidof ping ping6 pivot_root poweroff printf ps pwd rdate "
    "readlink realpath reboot renice reset resume rev rm rmdir rmmod route rpm "
    "rpm2cpio run-init run-parts sed seq setkeycodes setpriv setsid sh sha1sum "
    "sha256sum sha3sum sha512sum shred shuf sleep sort ssl_client "
    "start-stop-daemon stat strings stty su sulogin svc svok swapoff swapon "
    "switch_root sync sysctl syslogd tac tail tar taskset tee telnet telnetd "
    "test tftp time timeout top touch tr traceroute traceroute6 true truncate "
    "ts tty tunctl ubirename udhcpc udhcpc6 udhcpd uevent umount uname "
    "uncompress unexpand uniq unix2dos unlink unlzma unshare unxz unzip uptime "
    "usleep uudecode uuencode vconfig vi w watch watchdog wc wget which who "
    "whoami xargs xxd xz xzcat yes zcat";

// kurono built-ins worth a PATH name. names busybox also provides are skipped
// so `ls`, `ip`, `mount`, `wget` keep their normal linux behaviour; the kurono
// spelling is still reachable as `kcmd <name>`.
const char kWrappers[] =
    "ksys kdrv kinit kctl audio recovery persisttest gpu gpuprobe gpuaux "
    "gpumode gpuaccel display sysinfo hwinfo drivers lsblk lspci lsusb lscpu "
    "dmidecode hwfw iotop ss nic wifi nmcli journal ver version tree fls fcat "
    "codecs vgpu screenshot help usermode ken amdo kos";

bool is_applet(const char* name) {
    const char* p = kApplets;
    int nl = 0; while (name[nl]) nl++;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char* b = p;
        while (*p && *p != ' ') p++;
        if ((int)(p - b) == nl) {
            bool same = true;
            for (int i = 0; i < nl; i++) if (b[i] != name[i]) { same = false; break; }
            if (same) return true;
        }
    }
    return false;
}

int slen(const char* s) { int n = 0; while (s && s[n]) n++; return n; }

// create path -> target unless a real node already exists there. returns 1
// when this call created it.
int link_if_absent(const char* path, const char* target) {
    if (KVFS::Exists(path)) {
        // an existing symlink with a stale target is rewritten by Symlink; a
        // real file (recovery toolbox binary, user's own script) wins.
        KVFSNode* n = KVFS::Resolve(path);
        if (n && n->type != KVFS_SYMLINK) return 0;
    }
    return KVFS::Symlink(path, target) == 0 ? 1 : 0;
}

}  // namespace

// the linux guest runs from a shell (exec, push/pull, sync, build). make has no
// dependency on the .incbin file, so after editing delete its object file under build/system.
asm(".section .rodata\n"
    ".global g_kguest_sh\n"
    "g_kguest_sh:\n"
    ".incbin \"../tools/devkit/kguest.sh\"\n"
    ".global g_kguest_sh_end\n"
    "g_kguest_sh_end:\n"
    ".byte 0\n"
    ".previous\n");
// tools/devkit/kselftest.sh: /system/bin/kurono-selftest (boot flag kurono.devtest=1)
asm(".section .rodata\n"
    ".global g_kselftest_sh\n"
    "g_kselftest_sh:\n"
    ".incbin \"../tools/devkit/kselftest.sh\"\n"
    ".global g_kselftest_sh_end\n"
    "g_kselftest_sh_end:\n"
    ".byte 0\n"
    ".previous\n");
extern "C" const char g_kselftest_sh[];
extern "C" const char g_kselftest_sh_end[];
// tools/devkit/kcheck.sh: /system/bin/kcheck, one kernel file syntax-checked
// with the Makefile's flags
asm(".section .rodata\n"
    ".global g_kcheck_sh\n"
    "g_kcheck_sh:\n"
    ".incbin \"../tools/devkit/kcheck.sh\"\n"
    ".global g_kcheck_sh_end\n"
    "g_kcheck_sh_end:\n"
    ".byte 0\n"
    ".previous\n");
extern "C" const char g_kcheck_sh[];
extern "C" const char g_kcheck_sh_end[];
// tools/devkit/kwork.sh: /system/bin/kwork, and kbuild/ktest (links: the
// script dispatches on its name). the disk-backed /work area
asm(".section .rodata\n"
    ".global g_kwork_sh\n"
    "g_kwork_sh:\n"
    ".incbin \"../tools/devkit/kwork.sh\"\n"
    ".global g_kwork_sh_end\n"
    "g_kwork_sh_end:\n"
    ".byte 0\n"
    ".previous\n");
extern "C" const char g_kwork_sh[];
extern "C" const char g_kwork_sh_end[];
// tools/debian-gpu/install-nvidia.sh: /system/share/debian-gpu/install-nvidia.sh,
// fed to the debian guest with `kguest sh -t 3600 < ...` (kurono.vm.gpu=nvidia)
asm(".section .rodata\n"
    ".global g_kgpu_nvidia_sh\n"
    "g_kgpu_nvidia_sh:\n"
    ".incbin \"../tools/debian-gpu/install-nvidia.sh\"\n"
    ".global g_kgpu_nvidia_sh_end\n"
    "g_kgpu_nvidia_sh_end:\n"
    ".byte 0\n"
    ".previous\n");
extern "C" const char g_kgpu_nvidia_sh[];
extern "C" const char g_kgpu_nvidia_sh_end[];
extern "C" const char g_kguest_sh[];
extern "C" const char g_kguest_sh_end[];

namespace AgentTools {

void Install() {
    KVFS::Mkdirs("/system/bin");
    int links = 0;

    bool have_busybox = KVFS::Exists("/system/bin/busybox");
    if (have_busybox) {
        const char* p = kApplets;
        while (*p) {
            while (*p == ' ') p++;
            if (!*p) break;
            char name[40]; int n = 0;
            while (*p && *p != ' ' && n < 39) name[n++] = *p++;
            name[n] = 0;
            if (!n) continue;
            char path[64];
            int pl = 0;
            const char* pre = "/system/bin/";
            while (pre[pl]) { path[pl] = pre[pl]; pl++; }
            for (int i = 0; i < n && pl < 63; i++) path[pl++] = name[i];
            path[pl] = 0;
            links += link_if_absent(path, "/system/bin/busybox");
        }
    } else {
        SerialLogger::Log("[AgentTools] /system/bin/busybox missing: no applet links\r\n");
    }

    // ksh-run: the /dev/kshell client. borrow the embedded blob, never copy.
    if (EmbeddedUserprogs::HasKshrun()) {
        if (!KVFS::Exists("/system/bin/ksh-run")) {
            KVFS::WriteFileStatic("/system/bin/ksh-run",
                                  EmbeddedUserprogs::KshrunData(),
                                  EmbeddedUserprogs::KshrunSize());
        }
        KVFS::Chmod("/system/bin/ksh-run", 0755);
        links += link_if_absent("/system/bin/kcmd", "/system/bin/ksh-run");
    } else {
        SerialLogger::Log("[AgentTools] ksh-run not in this build: no kurono command bridge\r\n");
    }

    // kurono built-in names. skip any busybox applet spelling, and skip kcmd.
    if (KVFS::Exists("/system/bin/ksh-run")) {
        const char* p = kWrappers;
        while (*p) {
            while (*p == ' ') p++;
            if (!*p) break;
            char name[40]; int n = 0;
            while (*p && *p != ' ' && n < 39) name[n++] = *p++;
            name[n] = 0;
            if (!n || is_applet(name)) continue;
            char path[64];
            int pl = 0;
            const char* pre = "/system/bin/";
            while (pre[pl]) { path[pl] = pre[pl]; pl++; }
            for (int i = 0; i < n && pl < 63; i++) path[pl++] = name[i];
            path[pl] = 0;
            links += link_if_absent(path, "/system/bin/ksh-run");
        }
    }

    // the linux-visible account database. user_mgmt writes /etc/passwd through
    // the kvfs /etc symlink (/kurono/system/config), but a linux getpwuid reads
    // /system/etc/passwd; without this `whoami` said "unknown uid 1000" and
    // git could not find an author name. keep it minimal and stable.
    if (!KVFS::Exists("/system/etc/passwd")) {
        KVFS::Mkdirs("/system/etc");
        KVFS::WriteString("/system/etc/passwd",
            "root:x:0:0:root:/root:/bin/sh\n"
            "user:x:1000:1000:User:/home/user:/bin/bash\n");
    }
    if (!KVFS::Exists("/system/etc/group")) {
        KVFS::Mkdirs("/system/etc");
        KVFS::WriteString("/system/etc/group",
            "root:x:0:\n"
            "user:x:1000:\n");
    }

    // the small https downloader the package manager uses lives in a path user programs
    // cannot see, so expose it in their bin directory with a small curl front end. use
    // real curl when present.
    if (EmbeddedUserprogs::HasCurl()) {
        KAsset::Deliver("CURL    ELF", _binary_curl_elf_start, _binary_curl_elf_end);
        KAsset::EnsureVfsFile("/system/bin/curl", "CURL    ELF", _binary_curl_elf_start, _binary_curl_elf_end);
        KVFS::Chmod("/system/bin/curl", 0755);
    }
    if (EmbeddedUserprogs::HasKfetch()) {
        if (!KVFS::Exists("/system/bin/kfetch")) {
            KVFS::WriteFileStatic("/system/bin/kfetch",
                                  EmbeddedUserprogs::KfetchData(),
                                  EmbeddedUserprogs::KfetchSize());
        }
        KVFS::Chmod("/system/bin/kfetch", 0755);
        if (!KVFS::Exists("/system/bin/curl")) {
            static const char kCurl[] =
                "#!/system/bin/sh\n"
                "# minimal curl over busybox wget: -s -S -L -f -k -o FILE -O, -H, -A, -d URL (satoru)\n"
                "out=''; remote=0; url=''; opts=''\n"
                "while [ $# -gt 0 ]; do\n"
                "  case \"$1\" in\n"
                "    -s|--silent) opts=\"$opts -q\"; shift ;;\n"
                "    -S|--show-error|-L|--location|-f|--fail) shift ;;\n"
                "    -k|--insecure) opts=\"$opts --no-check-certificate\"; shift ;;\n"
                "    -o|--output) out=\"$2\"; shift 2 ;;\n"
                "    -O|--remote-name) remote=1; shift ;;\n"
                "    -H|--header) opts=\"$opts --header $2\"; shift 2 ;;\n"
                "    -A|--user-agent) opts=\"$opts --user-agent $2\"; shift 2 ;;\n"
                "    -d|--data|--data-raw) opts=\"$opts --post-data $2\"; shift 2 ;;\n"
                "    -X|--request) shift 2 ;;\n"
                "    -*) shift ;;\n"
                "    *) url=\"$1\"; shift ;;\n"
                "  esac\n"
                "done\n"
                "[ -z \"$url\" ] && { echo 'curl: no URL' >&2; exit 2; }\n"
                "if [ -n \"$out\" ]; then exec wget $opts -O \"$out\" \"$url\"; fi\n"
                "if [ $remote = 1 ]; then b=${url##*/}; [ -z \"$b\" ] && b=index.html; exec wget $opts -O \"$b\" \"$url\"; fi\n"
                "exec wget $opts -O - \"$url\"\n";
            KVFS::WriteString("/system/bin/curl", kCurl);
            KVFS::Chmod("/system/bin/curl", 0755);
        }
    }

    // git: static musl build (NO_CURL); https clone/fetch goes through the
    // git-remote-https helper installed below. an empty template dir stops
    // `git init` warning that the compiled-in templates are missing.
    if (EmbeddedUserprogs::HasGitStatic()) {
        KAsset::Deliver("GIT     ELF", _binary_git_elf_start, _binary_git_elf_end);
        KAsset::EnsureVfsFile("/system/bin/git", "GIT     ELF", _binary_git_elf_start, _binary_git_elf_end);
        KVFS::Chmod("/system/bin/git", 0755);
        KVFS::Mkdirs("/system/share/git-core/templates");
        // local clone/fetch and push exec these by name; git dispatches on argv[0]
        links += link_if_absent("/system/bin/git-upload-pack", "/system/bin/git");
        links += link_if_absent("/system/bin/git-receive-pack", "/system/bin/git");
        links += link_if_absent("/system/bin/git-upload-archive", "/system/bin/git");
    }
    // git's https transport: git execs git-remote-https from PATH, so the helper
    // and its http/https names sit next to it in /system/bin.
    if (EmbeddedUserprogs::HasGitHttp()) {
        KAsset::Deliver("GITHTTP ELF", _binary_githttp_elf_start, _binary_githttp_elf_end);
        KAsset::EnsureVfsFile("/system/bin/git-remote-http", "GITHTTP ELF", _binary_githttp_elf_start, _binary_githttp_elf_end);
        KVFS::Chmod("/system/bin/git-remote-http", 0755);
        links += link_if_absent("/system/bin/git-remote-https", "/system/bin/git-remote-http");
    }
    // the trust roots curl and git-remote-https are built to read
    // (/etc/ssl/certs/ca-certificates.crt), present from boot, not only once
    // claude or opencode started.
    if (EmbeddedUserprogs::HasCurl() || EmbeddedUserprogs::HasGitHttp()) ClaudeHost::EnsureCaBundle();

    // a real bash beats the busybox-sh shim for claude's shell snapshots and
    // for pipefail/arrays. it is a weak blob: absent from a slimmer build.
    if (EmbeddedUserprogs::HasBashStatic()) {
        KAsset::Deliver("BASH    ELF", _binary_bash_elf_start, _binary_bash_elf_end);
        KAsset::EnsureVfsFile("/system/bin/bash", "BASH    ELF", _binary_bash_elf_start, _binary_bash_elf_end);
        KVFS::Chmod("/system/bin/bash", 0755);
        links += link_if_absent("/system/bin/bash-static", "/system/bin/bash");
    }

    // kguest: drive the background linux guest (needs ksh-run for kcmd)
    if (KVFS::Exists("/system/bin/ksh-run")) {
        KVFS::WriteFileStatic("/system/bin/kguest", (const uint8_t*)g_kguest_sh,
                              (uint32_t)(g_kguest_sh_end - g_kguest_sh));
        KVFS::Chmod("/system/bin/kguest", 0755);
    }
    // kgit-cred: git's credential helper for github.com, a scoped token from
    // ~/.kurono/secrets/github-token (mode 600, carried by push_session.sh
    // --secret github-token:FILE). it only answers git's `get` on its pipe; the
    // token is never printed anywhere else.
    if (!KVFS::Exists("/system/bin/kgit-cred")) {
        static const char kCred[] =
            "#!/system/bin/sh\n"
            "# git credential helper: github token from ~/.kurono/secrets/github-token (satoru)\n"
            "[ \"$1\" = get ] || exit 0\n"
            "host=''\n"
            "while IFS= read -r l && [ -n \"$l\" ]; do case \"$l\" in host=*) host=${l#host=} ;; esac; done\n"
            "[ \"$host\" = github.com ] || exit 0\n"
            "f=${HOME:-/home/user}/.kurono/secrets/github-token\n"
            "[ -r \"$f\" ] || exit 0\n"
            "t=$(head -n 1 \"$f\" | tr -d '\\r\\n ')\n"
            "[ -n \"$t\" ] || exit 0\n"
            "printf 'username=x-access-token\\npassword=%s\\n' \"$t\"\n";
        KVFS::WriteString("/system/bin/kgit-cred", kCred);
        KVFS::Chmod("/system/bin/kgit-cred", 0755);
    }
    // ksym ADDR... [-e ELF]: kernel addresses to function + file:line with the
    // devkit's addr2line, against a kernel ELF you built (kbuild leaves the
    // unstripped one in /work/<tree>/build). it must be the ELF of the kernel the
    // address came from: check `kos boot cmdline` / the build you installed.
    if (!KVFS::Exists("/system/bin/ksym")) {
        static const char kKsym[] =
            "#!/system/bin/sh\n"
            "# ksym ADDR... [-e ELF]: kernel address -> function and source line (satoru)\n"
            "elf=''; a=''\n"
            "while [ $# -gt 0 ]; do case \"$1\" in -e) elf=$2; shift 2 ;; *) a=\"$a $1\"; shift ;; esac; done\n"
            "[ -n \"$a\" ] || { echo 'usage: ksym ADDR... [-e kurono_base.elf]' >&2; exit 2; }\n"
            "[ -n \"$elf\" ] || elf=$(ls -t /work/*/build/kurono_base.elf 2>/dev/null | head -1)\n"
            "[ -f \"$elf\" ] || { echo 'ksym: no kernel ELF: kbuild one, or give -e FILE' >&2; exit 2; }\n"
            "command -v addr2line >/dev/null || { echo 'ksym: no addr2line (kcmd devkit install)' >&2; exit 2; }\n"
            "echo \"ksym: $elf (it must be the ELF of the kernel the address came from)\"\n"
            "addr2line -f -C -i -e \"$elf\" $a\n";
        KVFS::WriteString("/system/bin/ksym", kKsym);
        KVFS::Chmod("/system/bin/ksym", 0755);
    }
    // this busybox has no nohup applet. an ignored SIGHUP survives exec, so trap '' HUP
    // plus exec is the whole job.
    if (!KVFS::Exists("/system/bin/nohup")) {
        static const char kNohup[] =
            "#!/system/bin/sh\n"
            "# nohup: run a command immune to hangups (satoru)\n"
            "[ $# -gt 0 ] || { echo 'usage: nohup COMMAND [ARG]...' >&2; exit 125; }\n"
            "trap '' HUP\n"
            "if [ -t 1 ]; then echo 'nohup: appending output to nohup.out' >&2; exec \"$@\" >> nohup.out 2>&1; fi\n"
            "exec \"$@\"\n";
        KVFS::WriteString("/system/bin/nohup", kNohup);
        KVFS::Chmod("/system/bin/nohup", 0755);
    }
    KVFS::WriteFileStatic("/system/bin/kwork", (const uint8_t*)g_kwork_sh, (uint32_t)(g_kwork_sh_end - g_kwork_sh));
    KVFS::Chmod("/system/bin/kwork", 0755);
    links += link_if_absent("/system/bin/kbuild", "/system/bin/kwork");
    links += link_if_absent("/system/bin/ktest", "/system/bin/kwork");
    KVFS::Mkdirs("/work");
    KVFS::Chown("/work", 1000, 1000);
    KVFS::WriteFileStatic("/system/bin/kcheck", (const uint8_t*)g_kcheck_sh, (uint32_t)(g_kcheck_sh_end - g_kcheck_sh));
    KVFS::Chmod("/system/bin/kcheck", 0755);
    KVFS::WriteFileStatic("/system/bin/kurono-selftest", (const uint8_t*)g_kselftest_sh,
                          (uint32_t)(g_kselftest_sh_end - g_kselftest_sh));
    KVFS::Chmod("/system/bin/kurono-selftest", 0755);
    // the debian guest's nvidia installer, read by kguest sh
    KVFS::Mkdirs("/system/share/debian-gpu");
    KVFS::WriteFileStatic("/system/share/debian-gpu/install-nvidia.sh", (const uint8_t*)g_kgpu_nvidia_sh,
                          (uint32_t)(g_kgpu_nvidia_sh_end - g_kgpu_nvidia_sh));
    KVFS::Chmod("/system/share/debian-gpu/install-nvidia.sh", 0755);

    SerialLogger::Log("[AgentTools] command tree ready: ");
    SerialLogger::LogDec(links);
    SerialLogger::Log(" links\r\n");
}

}

// end of file.
