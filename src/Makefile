
# Toolchain
# Use native GCC with -m64 if x86_64-elf isn't available
PREFIX  ?= x86_64-elf
HAVE_CROSS := $(shell which $(PREFIX)-g++ 2>/dev/null)
ifdef HAVE_CROSS
CC       = $(PREFIX)-gcc
CXX      = $(PREFIX)-g++
AS       = $(PREFIX)-as
LD       = $(PREFIX)-ld
OBJCOPY  = $(PREFIX)-objcopy
STRIP    = $(PREFIX)-strip
else
CC       = gcc
CXX      = g++
AS       = as
LD       = ld
OBJCOPY  = objcopy
STRIP    = strip
endif
NASM     = nasm

# EFI Loader Toolchain (gnu-efi)
EFI_CC       = gcc
EFI_LD       = ld
EFI_OBJCOPY  = objcopy
# gnu-efi location: the host's /usr, or the devkit's copy when Kurono builds itself
# (/system/devkit/usr/lib/crt0-efi-x86_64.o exists). every EFI_* path below can be
# overridden on the make command line, or set EFI_PREFIX alone.
EFI_DEVKIT   ?= /system/devkit
ifneq ($(wildcard $(EFI_DEVKIT)/usr/lib/crt0-efi-x86_64.o),)
EFI_PREFIX   ?= $(EFI_DEVKIT)/usr
else
EFI_PREFIX   ?= /usr
endif
EFI_INC      ?= -I$(EFI_PREFIX)/include/efi -I$(EFI_PREFIX)/include/efi/x86_64
EFI_LDS      ?= $(EFI_PREFIX)/lib/elf_x86_64_efi.lds
EFI_CFLAGS   = $(EFI_INC) -ffreestanding -fno-stack-protector -fpic \
               -fshort-wchar -mno-red-zone
EFI_LDFLAGS  = -nostdlib -znocombreloc -shared -Bsymbolic \
               -T $(EFI_LDS)
EFI_CRT0     ?= $(EFI_PREFIX)/lib/crt0-efi-x86_64.o
EFI_LIBS     ?= -L $(EFI_PREFIX)/lib -lgnuefi -lefi

# Directories
SRC      = .
BUILD    = ../build
ISO_DIR  = $(BUILD)/isodir
ALPINE_DIR = ../Alpine
DEBIAN_DIR = ../Debian

# Alpine Linux guest data (embedded via objcopy)
# These are only linked if the files exist (after running WSL extraction).
# the background vm's kernel + initramfs (Alpine 3.23.8 netboot 6.18.60 + the
# kurono initramfs, see tools/alpine_guest) live in ../Alpine as
# ALPKERN.BIN / ALPINIT.BIN; the old stock vmlinuz-virt / initramfs-virt pair is
# only the fallback when those are missing.
ALPINE_KERNEL_BIN  = $(firstword $(wildcard $(ALPINE_DIR)/ALPKERN.BIN) $(ALPINE_DIR)/vmlinuz-virt)
ALPINE_INITRD_BIN  = $(firstword $(wildcard $(ALPINE_DIR)/ALPINIT.BIN) $(ALPINE_DIR)/initramfs-virt)
ALPINE_KERNEL_OBJ  = $(BUILD)/alpine_kernel.o
ALPINE_INITRD_OBJ  = $(BUILD)/alpine_initramfs.o
ALPINE_OBJS        =
ifneq ($(wildcard $(ALPINE_KERNEL_BIN)),)
ALPINE_OBJS       += $(ALPINE_KERNEL_OBJ)
endif
ifneq ($(wildcard $(ALPINE_INITRD_BIN)),)
ALPINE_OBJS       += $(ALPINE_INITRD_OBJ)
endif

# Debian Linux guest rootfs (embedded via objcopy)
#
#  Off by default - the rootfs is ~108 MB and bloats the ISO.  Users
#  obtain it at runtime via `kpkg install debian`, which downloads it
#  to /var/lib/kurono/debian-rootfs.ext4 and then prompts to reboot
#  into the system update screen.  To force-embed for offline ISOs:
#      make EMBED_DEBIAN=1
DEBIAN_ROOTFS_BIN = $(DEBIAN_DIR)/debian-minbase.ext4
DEBIAN_ROOTFS_OBJ = $(BUILD)/debian_rootfs.o
DEBIAN_OBJS       =
ifeq ($(EMBED_DEBIAN),1)
ifneq ($(wildcard $(DEBIAN_ROOTFS_BIN)),)
DEBIAN_OBJS      += $(DEBIAN_ROOTFS_OBJ)
endif
endif

# Media assets (embedded via objcopy)
MEDIA_DIR     = ../archive/old_misc
DENJI_MP4_BIN = $(MEDIA_DIR)/denji.mp4
DENJI_MP4_OBJ = $(BUILD)/denji_mp4.o
DENJI_KVID_BIN = $(SRC)/media/denji.kvid
DENJI_KVID_OBJ = $(BUILD)/denji_kvid.o
# user-imported video
SSSTIK_MP4_BIN  = $(SRC)/media/ssstik.mp4
SSSTIK_MP4_OBJ  = $(BUILD)/ssstik_mp4.o
SSSTIK_KVID_BIN = $(SRC)/media/ssstik.kvid
SSSTIK_KVID_OBJ = $(BUILD)/ssstik_kvid.o
MEDIA_OBJS    =
ifneq ($(wildcard $(DENJI_MP4_BIN)),)
MEDIA_OBJS   += $(DENJI_MP4_OBJ)
endif
ifneq ($(wildcard $(DENJI_KVID_BIN)),)
MEDIA_OBJS   += $(DENJI_KVID_OBJ)
endif
ifneq ($(wildcard $(SSSTIK_MP4_BIN)),)
MEDIA_OBJS   += $(SSSTIK_MP4_OBJ)
endif
ifneq ($(wildcard $(SSSTIK_KVID_BIN)),)
MEDIA_OBJS   += $(SSSTIK_KVID_OBJ)
endif

# the goal is a kernel under 50 mb, so the big user programs (git, git-remote-http, curl, bash, musl
# libc, the ring-3 kui apps), the firefox runtime assets (xkb, fonts, nss libs, icu, pixbuf) and
# kld-acpi are pack files on the KURONO partition by default (make pack, root names in build/pack).
KURONO_PACK_USERPROGS ?= 1
KURONO_PACK_FFRT      ?= 1
KURONO_PACK_KLDACPI   ?= 1
ifeq ($(KURONO_EMBED_ALL),1)
KURONO_PACK_USERPROGS := 0
KURONO_PACK_FFRT      := 0
KURONO_PACK_KLDACPI   := 0
endif

# xkeyboard-config data (embedded via objcopy)
# gtk/gecko builds a default xkb keymap from names (evdev/pc105/us) at wl_seat
# init via xkbcommon, which needs the xkeyboard-config data the firefox tar
# omits; without it gdk g_error()s and gecko aborts. embedded ustar tree,
# unpacked to kvfs + pointed at by XKB_CONFIG_ROOT at firefox launch.
# the five firefox runtime assets below (xkb, fonts, nss libs, icu, pixbuf) are
# pack files by default (KURONO_PACK_FFRT, above); KURONO_PACK_FFRT=0 links them.
XKB_TAR_BIN  = $(SRC)/assets_xkb.tar
XKB_TAR_OBJ  = $(BUILD)/kurono_xkb.o
ifneq ($(wildcard $(XKB_TAR_BIN)),)
ifneq ($(KURONO_PACK_FFRT),1)
MEDIA_OBJS   += $(XKB_TAR_OBJ)
endif
endif

# the DejaVu fonts data (embedded via objcopy). Gecko's
# gfxPlatformFontList::GetDefaultFontLocked asserts when there are zero font families, so
# the real DejaVu TTFs (sans, serif, mono) are embedded. They are unpacked to /system/fonts
# at firefox launch, so fontconfig has a real default font.
FONTS_TAR_BIN = $(SRC)/assets_fonts.tar
FONTS_TAR_OBJ = $(BUILD)/kurono_fonts.o
# colour emoji and fallback fonts (tools/emoji/mk_fontpack.py, from the free fonts on this PC). root
# files on the KURONO partition, never linked into kurono_base.elf; the installer kernel carries
# them to write onto a new partition. without the fonts or python modules they are just absent.
EMOJI_TTF_SRC = /usr/share/fonts/truetype/noto/NotoColorEmoji.ttf
EMOJI_OK     := $(shell test -f $(EMOJI_TTF_SRC) && test -f /usr/share/unicode/emoji/emoji-test.txt && python3 -c 'import fontTools, PIL, lz4' >/dev/null 2>&1 && echo 1)
ifeq ($(EMOJI_OK),1)
EMOJI_PAK   = $(BUILD)/emoji/EMOJI.PAK
FALLBK_PAK  = $(BUILD)/emoji/FALLBK.PAK
NOTOEMJ_TTF = $(BUILD)/emoji/NOTOEMJI.TTF
EMOJI_OBJS  = $(BUILD)/kurono_emojipak.o $(BUILD)/kurono_fallbkpak.o $(BUILD)/kurono_notoemoji.o
else
$(info emoji packs not built: need fonts-noto-color-emoji fonts-noto-core fonts-droid-fallback fonts-nanum unicode-data python3-fonttools python3-lz4 python3-pil)
endif
ifneq ($(wildcard $(FONTS_TAR_BIN)),)
ifneq ($(KURONO_PACK_FFRT),1)
MEDIA_OBJS   += $(FONTS_TAR_OBJ)
endif
endif

# nss runtime libs (embedded via objcopy). The firefox tar does not ship libsqlite3.so.0 (its
# libmozsqlite3.so exports nothing), but libsoftokn3.so needs it through DT_NEEDED. Without it NSS
# init fails before cert9.db opens, and https breaks. A musl-built libsqlite3.so.0 is embedded and
# unpacked to /apps/firefox/lib at firefox launch, which also repairs persisted installs.
NSSLIBS_TAR_BIN = $(SRC)/assets_nsslibs.tar
NSSLIBS_TAR_OBJ = $(BUILD)/kurono_nsslibs.o
ifneq ($(wildcard $(NSSLIBS_TAR_BIN)),)
ifneq ($(KURONO_PACK_FFRT),1)
MEDIA_OBJS   += $(NSSLIBS_TAR_OBJ)
endif
endif


# ICU common data (embedded via objcopy)
# firefox links alpine's system icu, whose libicudata is a stub; without the
# real icudt78l.dat u_init fails and gecko MOZ_CRASHes with "ICU4CLibrary::
# Initialize() failed". written to /apps/firefox at firefox launch.
ICU_DAT_BIN = $(SRC)/assets/icu/icudt78l.dat
ICU_DAT_OBJ = $(BUILD)/kurono_icudt.o
ifneq ($(wildcard $(ICU_DAT_BIN)),)
ifneq ($(KURONO_PACK_FFRT),1)
MEDIA_OBJS  += $(ICU_DAT_OBJ)
endif
endif

# KLD firmware (optional, default off)
# fetch_firmware.sh puts the manifest's blobs in kld/firmware/ (gitignored).
# KURONO_KLD_FW=1 embeds them as a ustar that the kernel unpacks to
# /system/lib/firmware at boot; default builds and EFI cmdlines are untouched.
KLD_FW_DIR = $(abspath $(SRC)/../kld/firmware)
KLD_FW_TAR = $(BUILD)/kld_firmware.tar
KLD_FW_OBJ = $(BUILD)/kurono_kld_fw.o
ifeq ($(KURONO_KLD_FW),1)
ifneq ($(wildcard $(KLD_FW_DIR)/*),)
MEDIA_OBJS += $(KLD_FW_OBJ)
endif
endif

# Wi-Fi firmware the setup ISO carries (track wififw, installer kernel)
# The setup joins Wi-Fi before anything is installed; the kernel has no cd
# reader, so the pinned Wi-Fi firmware set (tools/linuxget/wifi_fw.py: the
# last ~6 years of Intel iwlwifi + mt7921e + rtw89 + regdb, from the rows of
# src/system/lg_fw_table.h) is packed by tools/linuxget/build_wifi_fw.sh into
# one lz4 container (tools/linuxget/mkfwimg.cpp, the kernel's own codec) and
# linked into the INSTALLER kernel only (kurono.elf; the base kernel reads the
# same FIRMWARE/ root files off the partition through KldFw). It is unpacked
# to /system/lib/firmware at boot (src/system/wifi_fw.cpp). Needs the fetched
# set in kld/firmware (gitignored); a build without it just does not carry it,
# and every file stays the online download (src/system/linux_get.cpp).
WIFI_FW_BIN      = $(BUILD)/wifi_fw.bin
WIFI_FW_OBJ      = $(BUILD)/wifi_fw_bin.o
WIFI_FW_SRC_DIR  = $(abspath $(SRC)/../kld/firmware)
WIFI_FW_LIMIT_MB = 40
# without a set of its own the setup takes the live stick's: an installer that carries no
# firmware has no wi-fi, and neither has the system it installs.
ifeq ($(wildcard $(WIFI_FW_SRC_DIR)/*.ucode),)
WIFI_FW_SRC_DIR  = $(abspath $(SRC)/../kld/stickfw)
endif
# the live stick's firmware container (WIFIFW.BIN in the KURONO root): the common
# wifi/bluetooth/graphics set from the same pinned table, lz4-packed by the same
# mkfwimg. built only when the fetched set is there.
STICK_FW_BIN     = $(BUILD)/stick_fw.bin
STICK_FW_SRC_DIR ?= $(abspath $(SRC)/../kld/stickfw)
STICK_FW_PROFILE ?= common
STICK_FW_LIMIT_MB ?= 96
ifeq ($(KURONO_WIFI_FW),0)
WIFI_FW_LINK_OBJ =
else ifneq ($(wildcard $(WIFI_FW_SRC_DIR)/*.ucode),)
WIFI_FW_LINK_OBJ = $(WIFI_FW_OBJ)
endif

# gdk-pixbuf 2.42 (embedded via objcopy)
# the firefox package's gdk-pixbuf 2.44 decodes through a stubbed-out glycin,
# so gtk aborts on its first icon. 2.42 has png/jpeg built in; written over the
# package copy at firefox launch. see assets/gdk-pixbuf/README.txt.
PIXBUF_BIN = $(SRC)/assets/gdk-pixbuf/libgdk_pixbuf-2.0.so.0
PIXBUF_OBJ = $(BUILD)/kurono_pixbuf.o
ifneq ($(wildcard $(PIXBUF_BIN)),)
ifneq ($(KURONO_PACK_FFRT),1)
MEDIA_OBJS += $(PIXBUF_OBJ)
endif
endif

# Inter UI typeface (embedded via objcopy)
# the modern ui style renders all text with inter regular + semibold through
# the stb_truetype engine. sil open font license 1.1, see assets/fonts/OFL.txt.
#
INTER_REG_BIN  = $(SRC)/assets/fonts/Inter-Regular.otf
INTER_SEMI_BIN = $(SRC)/assets/fonts/Inter-SemiBold.otf
INTER_REG_OBJ  = $(BUILD)/inter_regular.o
INTER_SEMI_OBJ = $(BUILD)/inter_semibold.o
MEDIA_OBJS    += $(INTER_REG_OBJ) $(INTER_SEMI_OBJ)
# dejavu sans mono for the terminal grid (bitstream vera license, see
# assets/fonts/LICENSE-DejaVu.txt).
MONO_BIN       = $(SRC)/assets/fonts/DejaVuSansMono.ttf
MONO_OBJ       = $(BUILD)/dejavu_mono.o
MEDIA_OBJS    += $(MONO_OBJ)
# red hat display (black, bold, semibold, medium) for the lock screen, sil open
# font license 1.1, see assets/fonts/OFL-RedHatDisplay.txt.
RHD_FACES      = Black Bold SemiBold Medium
RHD_OBJS       = $(foreach f,$(RHD_FACES),$(BUILD)/rhd_$(f).o)
MEDIA_OBJS    += $(RHD_OBJS)
# modern app icon artwork: 128 px premultiplied bitmaps rasterized from
# assets/icons/*.svg by tools/icons/icons_to_blob.py.
ICONS_BIN      = $(SRC)/assets/icons/modern_icons.bin
ICONS_OBJ      = $(BUILD)/modern_icons.o
MEDIA_OBJS    += $(ICONS_OBJ)
# compiled xkb keymaps for wayland clients, one per settings layout
# (tools/keymaps/gen_keymaps.py). weak symbols: absent means us only.
KEYMAPS_BIN    = $(SRC)/assets/keymaps/keymaps.bin
KEYMAPS_OBJ    = $(BUILD)/keymaps.o
MEDIA_OBJS    += $(KEYMAPS_OBJ)
# the compact time zone table (1970..2101, every IANA zone), generated from the
# pinned tzdata by tools/tzdata/gen_tzdb.py.
TZDB_BIN       = $(SRC)/assets/tz/tzdb.bin
TZDB_OBJ       = $(BUILD)/tzdb.o
MEDIA_OBJS    += $(TZDB_OBJ)

# User programs (test ELF64 binaries embedded into the kernel)
USERPROGS_DIR     = $(SRC)/userprogs
HELLO_USER_ELF    = $(BUILD)/userprogs/hello.elf
HELLO_USER_OBJ    = $(BUILD)/userprogs/hello_user_embed.o
HELLO_X64_ELF     = $(BUILD)/userprogs/hello_x64.elf
HELLO_X64_OBJ     = $(BUILD)/userprogs/hello_x64_user_embed.o
# prebuilt musl-static ET_EXEC hello, embedded as a blob
HELLO_MUSL_ELF    = $(USERPROGS_DIR)/hello_musl.elf
HELLO_MUSL_OBJ    = $(BUILD)/userprogs/hello_musl_user_embed.o
KPY_C_SRC         = $(USERPROGS_DIR)/kpython.c
KPY_ELF           = $(BUILD)/userprogs/kpython.elf
KPY_OBJ           = $(BUILD)/userprogs/kpython_user_embed.o
# musl-static ffmpeg with dav1d (~10 mb), built by tools/ffmpeg/build.sh, embedded as a blob
FFMPEG_ELF        = $(USERPROGS_DIR)/ffmpeg.elf
FFMPEG_OBJ        = $(BUILD)/userprogs/ffmpeg_user_embed.o
# raw-protocol wl_shm wayland test client (proves the compositor render path)
WLSHM_ELF         = $(USERPROGS_DIR)/wl_shm_test.elf
WLSHM_OBJ         = $(BUILD)/userprogs/wl_shm_test_user_embed.o
# pthreads smoke test (proves CLONE_THREAD + futex)
PTHREAD_ELF       = $(USERPROGS_DIR)/pthread_test.elf
PTHREAD_OBJ       = $(BUILD)/userprogs/pthread_test_user_embed.o
# L2 mmap hole reuse test (musl-static, built from source).
MMAPREUSE_SRC     = $(USERPROGS_DIR)/mmap_reuse_test.c
MMAPREUSE_ELF     = $(BUILD)/userprogs/mmap_reuse_test.elf
MMAPREUSE_OBJ     = $(BUILD)/userprogs/mmap_reuse_test_user_embed.o
# the signal-delivery self-test (proves rt_sigaction, procmask, sigreturn and kill) is built
# from source with musl-gcc, unlike the prebuilt .elf blobs, and then embedded.
# Inside Kurono the devkit's gcc already targets musl and there is no musl-gcc wrapper, so
# gcc and g++ are used there. A native build there fails on the musl-gcc.specs path.
ifeq ($(shell command -v musl-gcc 2>/dev/null),)
ifneq ($(wildcard /system/devkit/usr/lib),)
MUSLCC            ?= gcc
KUI_R3_CXX        ?= g++
endif
endif
MUSLCC            ?= musl-gcc
SIGNAL_SRC        = $(USERPROGS_DIR)/signal_test.c
SIGNAL_ELF        = $(BUILD)/userprogs/signal_test.elf
# interruptible-sleep self-test: nanosleep/usleep/clock_nanosleep timing +
# SIGALRM EINTR/rem/ignore + EINVAL, also from 3 pthreads at once.
SLEEPTEST_SRC     = $(USERPROGS_DIR)/sleeptest.c
SLEEPTEST_ELF     = $(BUILD)/userprogs/sleeptest.elf
SLEEPTEST_OBJ     = $(BUILD)/userprogs/sleeptest_user_embed.o
# close-on-exec + unix socket table self-test, `fdtest`
FDTEST_SRC        = $(USERPROGS_DIR)/fdtest.c
FDTEST_ELF        = $(BUILD)/userprogs/fdtest.elf
FDTEST_OBJ        = $(BUILD)/userprogs/fdtest_user_embed.o
IRQLAT_SRC        = $(USERPROGS_DIR)/irqlat.c
IRQLAT_ELF        = $(BUILD)/userprogs/irqlat.elf
IRQLAT_OBJ        = $(BUILD)/userprogs/irqlat_user_embed.o
# parked-poll restart cost probe (kurono.pollrestart=N[,kind])
POLLRESTART_SRC   = $(USERPROGS_DIR)/pollrestart.c
POLLRESTART_ELF   = $(BUILD)/userprogs/pollrestart.elf
POLLRESTART_OBJ   = $(BUILD)/userprogs/pollrestart_user_embed.o
# per-syscall cost probe (kurono.sysbench=N)
SYSBENCH_SRC      = $(USERPROGS_DIR)/sysbench.c
SYSBENCH_ELF      = $(BUILD)/userprogs/sysbench.elf
SYSBENCH_OBJ      = $(BUILD)/userprogs/sysbench_user_embed.o
# cpu-bound scaling probe across cores (kurono.smpscale)
SMPSCALE_SRC      = $(USERPROGS_DIR)/smpscale.c
SMPSCALE_ELF      = $(BUILD)/userprogs/smpscale.elf
SMPSCALE_OBJ      = $(BUILD)/userprogs/smpscale_user_embed.o
# posix_spawn of a static elf64 repro (kurono.spawntest=1)
SPAWNTEST_SRC     = $(USERPROGS_DIR)/spawntest.c
SPAWNTEST_ELF     = $(BUILD)/userprogs/spawntest.elf
SPAWNTEST_OBJ     = $(BUILD)/userprogs/spawntest_user_embed.o
# process / signal / limit system calls (kurono.proctest=1)
PROCTEST_SRC      = $(USERPROGS_DIR)/proctest.c
PROCTEST_ELF      = $(BUILD)/userprogs/proctest.elf
PROCTEST_OBJ      = $(BUILD)/userprogs/proctest_user_embed.o

# cloexec / unix socket cap / poll(-1) wakeup checks (kurono.opentest=1)
XDGOPEN_ELF       = $(BUILD)/userprogs/xdgopen.elf
XDGOPEN_OBJ       = $(BUILD)/userprogs/xdgopen_user_embed.o
OPENTEST_SRC      = $(USERPROGS_DIR)/opentest.c
OPENTEST_ELF      = $(BUILD)/userprogs/opentest.elf
OPENTEST_OBJ      = $(BUILD)/userprogs/opentest_user_embed.o
# shared mappings across fork, shared file maps and inotify (kurono.shmtest=1)
SHMTEST_SRC       = $(USERPROGS_DIR)/shmtest.c
SHMTEST_ELF       = $(BUILD)/userprogs/shmtest.elf
SHMTEST_OBJ       = $(BUILD)/userprogs/shmtest_user_embed.o
# busy load program for kurono.freezetest=6
FREEZEBUSY_SRC    = $(USERPROGS_DIR)/freezebusy.c
FREEZEBUSY_ELF    = $(BUILD)/userprogs/freezebusy.elf
FREEZEBUSY_OBJ    = $(BUILD)/userprogs/freezebusy_user_embed.o

# sysv ipc, fifos, hard links and errno values that report what really happened
# (kurono.ipctest=1).
IPCTEST_SRC       = $(USERPROGS_DIR)/ipctest.c
IPCTEST_ELF       = $(BUILD)/userprogs/ipctest.elf
IPCTEST_OBJ       = $(BUILD)/userprogs/ipctest_user_embed.o

# hostile pulse server protocol fuzz (kurono.pulsefuzz=1)
PULSEFUZZ_SRC     = $(USERPROGS_DIR)/pulsefuzz.c
PULSEFUZZ_ELF     = $(BUILD)/userprogs/pulsefuzz.elf
PULSEFUZZ_OBJ     = $(BUILD)/userprogs/pulsefuzz_user_embed.o

# hostile dbus session bus fuzz (kurono.dbusfuzz=1)
DBUSFUZZ_SRC      = $(USERPROGS_DIR)/dbusfuzz.c
DBUSFUZZ_ELF      = $(BUILD)/userprogs/dbusfuzz.elf
DBUSFUZZ_OBJ      = $(BUILD)/userprogs/dbusfuzz_user_embed.o

# hostile wayland protocol fuzz (kurono.wlfuzz=1)
WLFUZZ_SRC        = $(USERPROGS_DIR)/wlfuzz.c
WLFUZZ_ELF        = $(BUILD)/userprogs/wlfuzz.elf
WLFUZZ_OBJ        = $(BUILD)/userprogs/wlfuzz_user_embed.o

# open-file and path limits (kurono.limtest=1)
LIMTEST_SRC       = $(USERPROGS_DIR)/limtest.c
LIMTEST_ELF       = $(BUILD)/userprogs/limtest.elf
LIMTEST_OBJ       = $(BUILD)/userprogs/limtest_user_embed.o

# data volume standard test (kurono.dvtest=1)
DVTEST_SRC        = $(USERPROGS_DIR)/dvtest.c
DVTEST_ELF        = $(BUILD)/userprogs/dvtest.elf
DVTEST_OBJ        = $(BUILD)/userprogs/dvtest_user_embed.o

# af_inet loopback and server checks (kurono.lotest=1)
LOTEST_SRC        = $(USERPROGS_DIR)/lotest.c
LOTEST_ELF        = $(BUILD)/userprogs/lotest.elf
LOTEST_OBJ        = $(BUILD)/userprogs/lotest_user_embed.o
# hostile af_netlink and SIOCGIF checks (kurono.nltest=1)
NLTEST_SRC        = $(USERPROGS_DIR)/nltest.c
NLTEST_ELF        = $(BUILD)/userprogs/nltest.elf
NLTEST_OBJ        = $(BUILD)/userprogs/nltest_user_embed.o
# microphone privacy/capture client (kurono.mictest=...)
MICTEST_SRC       = $(USERPROGS_DIR)/mictest.c
MICTEST_ELF       = $(BUILD)/userprogs/mictest.elf
MICTEST_OBJ       = $(BUILD)/userprogs/mictest_user_embed.o
# screen sharing kernel side test (kurono.kcasttest=1)
KCASTTEST_SRC     = $(USERPROGS_DIR)/kcasttest.c
KCASTTEST_ELF     = $(BUILD)/userprogs/kcasttest.elf
KCASTTEST_OBJ     = $(BUILD)/userprogs/kcasttest_user_embed.o
# ring-3 xmm/mxcsr survival under preemption, faults, syscalls, signals (kurono.fpustress=1)
FPUSTRESS_SRC     = $(USERPROGS_DIR)/fpustress.c
FPUSTRESS_ELF     = $(BUILD)/userprogs/fpustress.elf
FPUSTRESS_OBJ     = $(BUILD)/userprogs/fpustress_user_embed.o
# statx(2) against stat(2), and the statx user-pointer / raw-node checks (kurono.statxtest=1).
STATXTEST_SRC     = $(USERPROGS_DIR)/statxtest.c
STATXTEST_ELF     = $(BUILD)/userprogs/statxtest.elf
STATXTEST_OBJ     = $(BUILD)/userprogs/statxtest_user_embed.o
KPRINT_SRC = $(addprefix $(USERPROGS_DIR)/kprint/,ipp.c net.c render.c printers.c jobs.c kprintd.c)
KPRINT_ELF = $(BUILD)/userprogs/kprintd.elf
KPRINT_OBJ = $(BUILD)/userprogs/kprintd_user_embed.o
# screen-cast portal service (kcastd) and its small test client
KCASTD_SRC        = $(addprefix $(USERPROGS_DIR)/kcastd/,kcastd.c dbus_client.c kdev.c)
KCASTD_HDR        = $(wildcard $(USERPROGS_DIR)/kcastd/*.h) $(SRC)/ui/kcast_proto.h
KCASTD_ELF        = $(BUILD)/userprogs/kcastd.elf
KCASTD_OBJ        = $(BUILD)/userprogs/kcastd_user_embed.o
# our own libpipewire-0.3.so.0, kept built: userprogs/kpw/build.sh makes it from the pipewire 1.4.9 headers
KPW_SO            = $(USERPROGS_DIR)/kpw/libpipewire-0.3.so.0
KPW_OBJ           = $(BUILD)/userprogs/kpw_so_embed.o
# h.264, hevc, aac and mp3 for firefox, kept built: tools/media-av/build_ffcodecs.sh makes both from ffmpeg 5.1.11
FFAVC_SO          = $(USERPROGS_DIR)/ffcodecs/libavcodec.so.59
FFAVU_SO          = $(USERPROGS_DIR)/ffcodecs/libavutil.so.57
FFAVC_OBJ         = $(BUILD)/userprogs/ffavc_so_embed.o
FFAVU_OBJ         = $(BUILD)/userprogs/ffavu_so_embed.o
KCASTCLI_SRC      = $(abspath $(SRC)/../tools/kcast/client.c) $(USERPROGS_DIR)/kcastd/dbus_client.c
KCASTCLI_ELF      = $(BUILD)/userprogs/kcastcli.elf
KCASTCLI_OBJ      = $(BUILD)/userprogs/kcastcli_user_embed.o
AUDIOD_SRC        = $(USERPROGS_DIR)/audiod.c
AUDIOD_ELF        = $(BUILD)/userprogs/audiod.elf
AUDIOD_OBJ        = $(BUILD)/userprogs/audiod_user_embed.o
# ring-3 live wallpaper daemon: kvid decode + scale into the compositor's rings
# the threads a linux guest's cpus run on
KVCP_SRC          = $(USERPROGS_DIR)/kvcpud.c
KVCP_ELF          = $(BUILD)/userprogs/kvcpud.elf
KVCP_OBJ          = $(BUILD)/userprogs/kvcpud_user_embed.o
KWPD_SRC          = $(USERPROGS_DIR)/kwallpaperd.c
KWPD_ELF          = $(BUILD)/userprogs/kwallpaperd.elf
KWPD_OBJ          = $(BUILD)/userprogs/kwallpaperd_user_embed.o
# /system/bin/kaudio: writes audio restart/stop/status to /dev/kaudio
KAUDIO_SRC        = $(USERPROGS_DIR)/kaudio.c
KAUDIO_ELF        = $(BUILD)/userprogs/kaudio.elf
KAUDIO_OBJ        = $(BUILD)/userprogs/kaudio_user_embed.o
PULSETEST_SRC     = $(USERPROGS_DIR)/pulsetest.c
PULSETEST_LIB     = $(BUILD)/userprogs/pulsetest_lib.o
# kld phase-c network a/b instrument (kurono.kld.bench=1)
KLDBENCH_SRC      = $(USERPROGS_DIR)/kldnetbench.c
KLDBENCH_ELF      = $(BUILD)/userprogs/kldnetbench.elf
KLDBENCH_OBJ      = $(BUILD)/userprogs/kldnetbench_user_embed.o
# kld acpica container, prebuilt by kld/acpi/Makefile (make kurono)
KLDACPI_ELF       = $(USERPROGS_DIR)/kld_acpi.elf
KLDACPI_OBJ       = $(if $(wildcard $(KLDACPI_ELF)),$(BUILD)/userprogs/kld_acpi_user_embed.o,)
# klkl (tools/lkl): the linux filesystem drivers as one ring-3 program, a pack
# file (KLKL.ELF) and part of the installer kernel. tools/lkl/pack_klkl.sh builds
# it from source into build/userprogs; without an LKL tree it says so, and
# release_check.sh fails on the missing pack file. GPL-2.0, never linked into
# the kernel's code.
KLKL_ELF          = $(BUILD)/userprogs/klkl.elf
KLKL_OBJ          = $(if $(wildcard $(KLKL_ELF)),$(BUILD)/userprogs/klkl_user_embed.o,)
ifneq ($(KURONO_NO_KLD),1)
_KLKL_BUILT       := $(shell sh ../tools/lkl/pack_klkl.sh ../build/userprogs/klkl.elf 1>&2)
ifneq ($(.SHELLSTATUS),0)
$(error klkl: tools/lkl/pack_klkl.sh failed; KLKL.ELF cannot be built)
endif
endif
UATEST_SRC        = $(USERPROGS_DIR)/uatest.c
UATEST_ELF        = $(BUILD)/userprogs/uatest.elf
UATEST_OBJ        = $(BUILD)/userprogs/uatest_user_embed.o
KENTEST_SRC       = $(USERPROGS_DIR)/kentest.c
KENTEST_ELF       = $(BUILD)/userprogs/kentest.elf
KENTEST_OBJ       = $(BUILD)/userprogs/kentest_user_embed.o
BTKEYTEST_SRC     = $(SRC)/../tools/bt/emu/btkeytest.c
BTKEYTEST_ELF     = $(BUILD)/userprogs/btkeytest.elf
BTKEYTEST_OBJ     = $(BUILD)/userprogs/btkeytest_user_embed.o
# ring-3 memory fill and verify across most of free ram (kurono.memtest=1). This is the
# user-space check that the pmm manages ram above 16 gb.
MEMTEST_SRC       = $(USERPROGS_DIR)/memtest.c
MEMTEST_ELF       = $(BUILD)/userprogs/memtest.elf
MEMTEST_OBJ       = $(BUILD)/userprogs/memtest_user_embed.o
# allocate more anonymous memory than RAM, verify every byte (kurono.kmemalloc=1).
# the user-space gate for KMemX: the sum fits only when cold pages compress.
KMEMALLOC_SRC     = $(USERPROGS_DIR)/kmemalloc.c
KMEMALLOC_ELF     = $(BUILD)/userprogs/kmemalloc.elf
KMEMALLOC_OBJ     = $(BUILD)/userprogs/kmemalloc_user_embed.o
# fork/exec/mmap/thread churn for the leak census (kurono.churn=1).
CHURN_SRC         = $(USERPROGS_DIR)/churn.c
CHURN_ELF         = $(BUILD)/userprogs/churn.elf
CHURN_OBJ         = $(BUILD)/userprogs/churn_user_embed.o
# wait4/exit and vfork publish-order stress (kurono.echildtest=1).
ECHILDTEST_SRC    = $(USERPROGS_DIR)/echildtest.c
ECHILDTEST_ELF    = $(BUILD)/userprogs/echildtest.elf
ECHILDTEST_OBJ    = $(BUILD)/userprogs/echildtest_user_embed.o
# i386 vfork-exec regression check (kurono.vforkexectest=1).
VFX_SRC           = $(USERPROGS_DIR)/vforkexectest.c
VFX_ELF           = $(BUILD)/userprogs/vforkexectest.elf
VFX_OBJ           = $(BUILD)/userprogs/vforkexectest_user_embed.o
# concurrent ext4 stress against the kurono.ext4test=1 volume.
EXT4TEST_SRC      = $(USERPROGS_DIR)/ext4test.c
EXT4TEST_ELF      = $(BUILD)/userprogs/ext4test.elf
EXT4TEST_OBJ      = $(BUILD)/userprogs/ext4test_user_embed.o
# exec and mmap of regular files on an ext4 volume.
MMAPTEST_SRC      = $(USERPROGS_DIR)/mmaptest.c
MMAPTEST_ELF      = $(BUILD)/userprogs/mmaptest.elf
MMAPTEST_OBJ      = $(BUILD)/userprogs/mmaptest_user_embed.o
KSHTEST_SRC       = $(USERPROGS_DIR)/kshtest.c
KSHTEST_ELF       = $(BUILD)/userprogs/kshtest.elf
KSHTEST_OBJ       = $(BUILD)/userprogs/kshtest_user_embed.o
# ksh-run: the linux-side client for /dev/kshell, so claude's bash reaches
# ksys/kdrv/kinit/audio and the rest of the kurono shell.
KSHRUN_SRC        = $(USERPROGS_DIR)/kshrun.c
KSHRUN_ELF        = $(BUILD)/userprogs/kshrun.elf
KSHRUN_OBJ        = $(BUILD)/userprogs/kshrun_user_embed.o
# kxfer: the guest side of the vmshare file channel, pushed into a linux guest once by `vm xprep`
KXFER_SRC         = $(SRC)/../tools/selfhost/kxfer.c
KXFER_ELF         = $(BUILD)/userprogs/kxfer.elf
KXFER_OBJ         = $(BUILD)/userprogs/kxfer_user_embed.o
# third-party linux binary smoke test (kurono.bbtest=1). a prebuilt static
# busybox: the point is that we did NOT compile it, so it exercises the kls
# syscall surface the way a real recovery tool would.
BBOX_ELF          = $(USERPROGS_DIR)/busybox.elf
# optional: the blob is not committed, so a fresh clone links without it
BBOX_OBJ          = $(if $(wildcard $(BBOX_ELF)),$(BUILD)/userprogs/busybox_user_embed.o,)
# a fresh checkout has no busybox.elf, because it is gitignored. The kernel then boots with
# no shell, so the agent tools, kurono.devtest and recovery have nothing to run.
$(if $(wildcard $(BBOX_ELF)),,$(warning src/userprogs/busybox.elf is missing (gitignored blob, copy it from the main checkout): this kernel has no busybox, so no shell, applets, devtest or recovery tools))
# a real static bash for claude's bash tool. optional prebuilt blob like
# busybox; without it claude_host lays its busybox-sh shim named bash.
BASH_ELF          = $(USERPROGS_DIR)/bash.elf
BASH_OBJ          = $(if $(wildcard $(BASH_ELF)),$(BUILD)/userprogs/bash_user_embed.o,)
# a static musl git (local clone/status/diff/commit; no https transport). also
# an optional prebuilt blob so a clone without it still builds.
GIT_ELF           = $(USERPROGS_DIR)/git.elf
GIT_OBJ           = $(if $(wildcard $(GIT_ELF)),$(BUILD)/userprogs/git_user_embed.o,)
# git-remote-http(s) and curl: static musl, curl 8.11.1 + openssl 3.4.1 + zlib, built by
# tools/devkit/build_git_https.sh. git itself stays NO_CURL; it execs the helper from PATH.
GITHTTP_ELF       = $(USERPROGS_DIR)/githttp.elf
GITHTTP_OBJ       = $(if $(wildcard $(GITHTTP_ELF)),$(BUILD)/userprogs/githttp_user_embed.o,)
CURL_ELF          = $(USERPROGS_DIR)/curl.elf
CURL_OBJ          = $(if $(wildcard $(CURL_ELF)),$(BUILD)/userprogs/curl_user_embed.o,)
# the toolchain pack (gcc, binutils, make, strace, ...): never linked, only copied by
# `make pack` as DEVKIT.TAR; Kurono unpacks it on demand (`devkit install`). built by
# tools/devkit/mkdevkit.sh into ../devkit/ (not tracked, ~100+ mb).
DEVKIT_TAR        ?= $(SRC)/../devkit/DEVKIT.TAR
# ai recovery client. links the vendored musl bearssl; see
# src/third_party/bearssl/README.md for why debian's copy cannot be used.
BEARSSL_DIR       = $(SRC)/third_party/bearssl
# vendored lwext4 (journal replay, see src/third_party/lwext4/VENDORED.md).
LWEXT4_DIR        = $(SRC)/third_party/lwext4
LWEXT4_PORT_DIR   = $(SRC)/third_party/lwext4_port
DSAI_SRC          = $(USERPROGS_DIR)/dsai.c
DSAI_ELF          = $(BUILD)/userprogs/dsai.elf
DSAI_OBJ          = $(if $(wildcard $(DSAI_SRC)),$(BUILD)/userprogs/dsai_user_embed.o,)
# optional api key baked into the image at /system/etc/deepseek.key.
# DELIBERATELY EMPTY BY DEFAULT - opt in per build with
#   make iso DSAI_KEY_FILE=/var/tmp/deepseek.key
# pointing this at a real path by default would silently embed a live
# credential in every iso built on a machine that happens to have the file.
#
DSAI_KEY_FILE    ?=
# https downloader for `kpkg install claude` (musl-static + bearssl, like dsai).
# optional like the other blobs: without musl-gcc the build still links and kpkg
# says the helper is missing.
KFETCH_SRC        = $(USERPROGS_DIR)/kfetch.c
KFETCH_ELF        = $(BUILD)/userprogs/kfetch.elf
KFETCH_OBJ        = $(if $(wildcard $(KFETCH_SRC)),$(BUILD)/userprogs/kfetch_user_embed.o,)
DSAI_KEY_OBJ      = $(if $(wildcard $(DSAI_KEY_FILE)),$(BUILD)/userprogs/dsai_key_embed.o,)
# the linux setup (system/linux_get.cpp): kapk checks alpine's signed index and
# packages and lays out the builder initramfs, guestkit.tar is what the builder
# vm runs (tools/linuxget/kit + both guest overlays + the static guest tools).
# both optional: without them the setup offers no linux download.
KAPK_SRC          = $(USERPROGS_DIR)/kapk.c
KAPK_ELF          = $(BUILD)/userprogs/kapk.elf
KAPK_OBJ          = $(if $(wildcard $(KAPK_SRC)),$(BUILD)/userprogs/kapk_user_embed.o,)
GUESTKIT_DIR      = $(BUILD)/guestkit
GUESTKIT_TAR      = $(BUILD)/guestkit.tar
GUESTKIT_OBJ      = $(if $(wildcard $(SRC)/../tools/linuxget/kit/init),$(BUILD)/guestkit_embed.o,)
# My Linux (virt/ownlinux.cpp): the initramfs init, the agent and the network fallback for
# the user's installed linux, kunzstd (prebuilt, built by tools/ownlinux/build_kunzstd.sh)
# and a static kwl-proxy.
OWNKIT_DIR        = $(BUILD)/ownkit
OWNKIT_TAR        = $(BUILD)/ownkit.tar
OWNKIT_OBJ        = $(if $(wildcard $(SRC)/../tools/ownlinux/init),$(BUILD)/ownkit_embed.o,)
OWNKIT_SRCS       = $(wildcard $(SRC)/../tools/ownlinux/init $(SRC)/../tools/ownlinux/agent $(SRC)/../tools/ownlinux/net.sh \
                      $(SRC)/../tools/ownlinux/udhcpc.script $(SRC)/../tools/ownlinux/bin/kunzstd \
                      $(SRC)/../tools/guest_sync/kurono-init $(SRC)/../tools/guest_sync/kurono-proxy-sync) \
                    $(SRC)/../tools/debian_guest/src/kwl-proxy.c \
                    $(SRC)/../tools/debian_guest/overlay/usr/sbin/kurono-init \
                    $(SRC)/../tools/alpine_guest/overlay/etc/init.d/kwl-proxy
GUESTKIT_SRCS     = $(shell find $(SRC)/../tools/linuxget/kit $(SRC)/../tools/debian_guest/overlay \
                      $(SRC)/../tools/alpine_guest/overlay -type f 2>/dev/null) \
                    $(SRC)/../tools/debian_guest/src/kwl-proxy.c $(SRC)/../tools/debian_guest/src/kwl-audio.c \
                    $(SRC)/../tools/debian_guest/initramfs_init.sh $(SRC)/../tools/alpine_guest/scripts/init.sh
# printing runtime: alpine's libcups and pdftoppm (tools/printing/README.md).
# optional and never downloaded by make: the installer kernel links it when
# tools/printing/PRINTRT.TAR is already built, so an installed system gets it.
PRINTRT_TAR       = $(abspath $(SRC)/../tools/printing/PRINTRT.TAR)
PRINTRT_OBJ       = $(if $(wildcard $(PRINTRT_TAR)),$(BUILD)/printrt_tar.o,)
# the four places of the fault screen, made by tools/faultscreen/make_places.sh. not in git.
# without them the screen is a plain one, so a release (KURONO_RELEASE=1) stops here.
FAULT_PIC_NAMES   = BEND DOOR SHELTER POOL
FAULT_PIC_DIR    ?= $(abspath $(SRC)/../tools/faultscreen/places)
FAULT_PIC_OBJS    = $(foreach n,$(FAULT_PIC_NAMES),$(if $(wildcard $(FAULT_PIC_DIR)/F$(n).PIC),$(BUILD)/fault_$(n).o))
# the kld driver containers: family:8.3 root file, one list for build/pack and
# the setup kernel's DRVSET.TAR.
KLD_CONTAINER_LIST = e1000e:KLDE1K.ELF rtl8139:KLD8139.ELF e1000:KLD1000.ELF \
  igb:KLDIGB.ELF pcnet32:KLDPCNT.ELF ne2k_pci:KLDNE2K.ELF \
  vmxnet3:KLDVMX3.ELF virtio_net:KLDVIRT.ELF virtio_blk:KLDVBLK.ELF \
  usbxhci:KLDUSB.ELF usb_storage:KLDUSBS.ELF usbnet:KLDUSBN.ELF \
  ahci:KLDAHCI.ELF iwlwifi:KLDIWL.ELF drmcirrus:KLDCIR.ELF \
  bochs:KLDBOC.ELF i915:KLDI915.ELF nouveau:KLDNVID.ELF sndhda:KLDHDA.ELF \
  virtio_gpu:KLDVGPU.ELF sndusb:KLDSNDU.ELF usbserial:KLDUSBR.ELF \
  hwsim:KLDSIM.ELF mt7921e:KLDMT21.ELF mt7925:KLDMT25.ELF \
  ath11k:KLDATH11.ELF ath12k:KLDATH12.ELF rtw89:KLDRTW89.ELF \
  i2chid:KLDI2C.ELF acpi:KLDACPI.ELF btusb:KLDBT.ELF uvc:KLDUVC.ELF r8169:KLDR8169.ELF \
  igc:KLDIGC.ELF tg3:KLDTG3.ELF atlantic:KLDATL.ELF alx:KLDALX.ELF

# the setup kernel's set: every container except the test radio and kld-acpi
# (already a pack file). only containers present at build time go in.
DRVSET_PAIRS = $(filter-out hwsim:KLDSIM.ELF acpi:KLDACPI.ELF,$(KLD_CONTAINER_LIST))
DRVSET_TAR   = $(BUILD)/DRVSET.TAR
DRVSET_OBJ   = $(BUILD)/drvset_tar.o
DRVSET_STAMP = $(BUILD)/.drvset_inputs
DRVSET_SRCS  = $(foreach p,$(DRVSET_PAIRS),$(wildcard $(abspath $(SRC)/../kld/build/$(firstword $(subst :, ,$(p))))/kld-$(firstword $(subst :, ,$(p))).elf))
# recovery toolbox: a ustar of musl-static rescue tools, unpacked to /usr/bin
# at boot. optional like the other blobs.
RTOOLS_TAR        = $(USERPROGS_DIR)/recovery_tools.tar
RTOOLS_OBJ        = $(if $(wildcard $(RTOOLS_TAR)),$(BUILD)/userprogs/recovery_tools_embed.o,)
KLDE1K_ELF        = $(USERPROGS_DIR)/kld_e1000e.elf
# optional: build output of kld/Makefile, only linked when present
KLDE1K_OBJ        = $(if $(wildcard $(KLDE1K_ELF)),$(BUILD)/userprogs/kld_e1000e_user_embed.o,)
# rtl8139 nic container (QEMU -device rtl8139), built by kld/Makefile.
KLD8139_ELF       = $(USERPROGS_DIR)/kld_rtl8139.elf
KLD8139_OBJ       = $(if $(wildcard $(KLD8139_ELF)),$(BUILD)/userprogs/kld_rtl8139_user_embed.o,)
# e1000 nic container (QEMU -device e1000, the 82540EM), built by kld/Makefile.
# a separate driver from e1000e: QEMU's e1000 model is the 82540EM (8086:100e).
#
KLD1000_ELF       = $(USERPROGS_DIR)/kld_e1000.elf
KLD1000_OBJ       = $(if $(wildcard $(KLD1000_ELF)),$(BUILD)/userprogs/kld_e1000_user_embed.o,)
# igb nic container (QEMU -device igb, the 82576), built by kld/Makefile.
KLDIGB_ELF        = $(USERPROGS_DIR)/kld_igb.elf
KLDIGB_OBJ        = $(if $(wildcard $(KLDIGB_ELF)),$(BUILD)/userprogs/kld_igb_user_embed.o,)
# pcnet32 nic container (QEMU -device pcnet, the 79c970 PCnet-PCI II).
#
KLDPCNT_ELF       = $(USERPROGS_DIR)/kld_pcnet32.elf
KLDPCNT_OBJ       = $(if $(wildcard $(KLDPCNT_ELF)),$(BUILD)/userprogs/kld_pcnet32_user_embed.o,)
# ne2k-pci nic container (QEMU -device ne2k_pci, the RTL8029).
KLDNE2K_ELF       = $(USERPROGS_DIR)/kld_ne2k_pci.elf
KLDNE2K_OBJ       = $(if $(wildcard $(KLDNE2K_ELF)),$(BUILD)/userprogs/kld_ne2k_pci_user_embed.o,)
# vmxnet3 nic container (QEMU -device vmxnet3).
KLDVMX_ELF        = $(USERPROGS_DIR)/kld_vmxnet3.elf
KLDVMX_OBJ        = $(if $(wildcard $(KLDVMX_ELF)),$(BUILD)/userprogs/kld_vmxnet3_user_embed.o,)
# virtio-net nic container (QEMU -device virtio-net-pci), built by kld/Makefile.
# the virtio bus + the modern/legacy pci transport + the net driver.
KLDVIRT_ELF       = $(USERPROGS_DIR)/kld_virtio_net.elf
KLDVIRT_OBJ       = $(if $(wildcard $(KLDVIRT_ELF)),$(BUILD)/userprogs/kld_virtio_net_user_embed.o,)
# virtio-blk container (QEMU -device virtio-blk-pci), built by kld/Makefile.
# the virtio transport + the block driver + the real block core underneath it.
#
KLDVBLK_ELF       = $(USERPROGS_DIR)/kld_virtio_blk.elf
KLDVBLK_OBJ       = $(if $(wildcard $(KLDVBLK_ELF)),$(BUILD)/userprogs/kld_virtio_blk_user_embed.o,)
# usb xhci host container (QEMU -device qemu-xhci), built by kld/Makefile. the
# usb core + the xhci hcd; it enumerates whatever is on the controller.
KLDUSB_ELF        = $(USERPROGS_DIR)/kld_usbxhci.elf
KLDUSB_OBJ        = $(if $(wildcard $(KLDUSB_ELF)),$(BUILD)/userprogs/kld_usbxhci_user_embed.o,)
# usb mass-storage container (QEMU -device usb-storage behind qemu-xhci), built
# by kld/Makefile. the usb core + xhci hcd + usb-storage + the scsi core/sd_mod
# + the real block core; it enumerates the emulated disk up to a gendisk.
KLDUSBS_ELF       = $(USERPROGS_DIR)/kld_usb_storage.elf
KLDUSBS_OBJ       = $(if $(wildcard $(KLDUSBS_ELF)),$(BUILD)/userprogs/kld_usb_storage_user_embed.o,)
# usb-net container (QEMU -device usb-net behind qemu-xhci), built by kld/Makefile.
# usbnet + cdc_ether + rndis_host over usbcore + xhci; it attaches eth0.
#
KLDAHCI_ELF       = $(USERPROGS_DIR)/kld_ahci.elf
KLDAHCI_OBJ       = $(if $(wildcard $(KLDAHCI_ELF)),$(BUILD)/userprogs/kld_ahci_user_embed.o,)
KLDUBNET_ELF      = $(USERPROGS_DIR)/kld_usbnet.elf
KLDUBNET_OBJ      = $(if $(wildcard $(KLDUBNET_ELF)),$(BUILD)/userprogs/kld_usbnet_user_embed.o,)
KLDDCIRRUS_ELF     = $(USERPROGS_DIR)/kld_drmcirrus.elf
KLDDCIRRUS_OBJ     = $(if $(wildcard $(KLDDCIRRUS_ELF)),$(BUILD)/userprogs/kld_drmcirrus_user_embed.o,)
KLDBOCHS_ELF       = $(USERPROGS_DIR)/kld_bochs.elf
KLDBOCHS_OBJ       = $(if $(wildcard $(KLDBOCHS_ELF)),$(BUILD)/userprogs/kld_bochs_user_embed.o,)
# i915 display container (d4): embed builds only, like bochs.
KLDI915_ELF        = $(USERPROGS_DIR)/kld_i915.elf
# nouveau (6.18.71): a pack file only, never linked in
KLDNVID_ELF        = $(USERPROGS_DIR)/kld_nouveau.elf
KLDI915_OBJ        = $(if $(wildcard $(KLDI915_ELF)),$(BUILD)/userprogs/kld_i915_user_embed.o,)
# shim self-test container (kurono.kld=apitest); built by kld/Makefile like the
# e1000e one and optional in the same way.
KLDAPITEST_ELF    = $(USERPROGS_DIR)/kld_apitest.elf
KLDAPITEST_OBJ    = $(if $(wildcard $(KLDAPITEST_ELF)),$(BUILD)/userprogs/kld_apitest_user_embed.o,)
# the real touchpad family (kurono.kld=i2chid), embedded like the acpi one.
KLDI2CHID_ELF     = $(USERPROGS_DIR)/kld_i2chid.elf
KLDI2CHID_OBJ     = $(if $(wildcard $(KLDI2CHID_ELF)),$(BUILD)/userprogs/kld_i2chid_user_embed.o,)
# iwlwifi hardware container (kurono.kld=iwlwifi).
KLDIWL_ELF        = $(USERPROGS_DIR)/kld_iwlwifi.elf
KLDIWL_OBJ        = $(if $(wildcard $(KLDIWL_ELF)),$(BUILD)/userprogs/kld_iwlwifi_user_embed.o,)
# intel hd-audio container (kurono.kldtest=sndhda / kurono.kld.take=8086:2668),
# built by kld/Makefile.
KLDSNDHDA_ELF     = $(USERPROGS_DIR)/kld_sndhda.elf
KLDSNDHDA_OBJ     = $(if $(wildcard $(KLDSNDHDA_ELF)),$(BUILD)/userprogs/kld_sndhda_user_embed.o,)
# virtio-gpu container (kurono.kldtest=virtio_gpu / kurono.kld.take=1af4:1050),
# built by kld/Makefile: the unmodified upstream virtio-gpu driver, the only GPU
# whose real drawing path a QEMU boot can exercise.
KLDVGPU_ELF       = $(USERPROGS_DIR)/kld_virtio_gpu.elf
KLDVGPU_OBJ       = $(if $(wildcard $(KLDVGPU_ELF)),$(BUILD)/userprogs/kld_virtio_gpu_user_embed.o,)
# USB Audio Class container (kurono.kldtest=sndusb / kurono.kld.take=1b36:000d),
# built by kld/Makefile.
KLDSNDUSB_ELF     = $(USERPROGS_DIR)/kld_sndusb.elf
KLDSNDUSB_OBJ     = $(if $(wildcard $(KLDSNDUSB_ELF)),$(BUILD)/userprogs/kld_sndusb_user_embed.o,)
# USB serial container (kurono.kldtest=usbserial / kurono.kld.take=1b36:000d),
# built by kld/Makefile.
KLDUSBSER_ELF     = $(USERPROGS_DIR)/kld_usbserial.elf
KLDUSBSER_OBJ     = $(if $(wildcard $(KLDUSBSER_ELF)),$(BUILD)/userprogs/kld_usbserial_user_embed.o,)
# simulated wifi radio container (kurono.kldtest=hwsim), built by kld/Makefile.
# a platform family: no pci device, started directly by the kld-auto runner.
#
KLDHWSIM_ELF      = $(USERPROGS_DIR)/kld_hwsim.elf
KLDHWSIM_OBJ      = $(if $(wildcard $(KLDHWSIM_ELF)),$(BUILD)/userprogs/kld_hwsim_user_embed.o,)
SIGNAL_OBJ        = $(BUILD)/userprogs/signal_test_user_embed.o
# parallel tree-walk regression for the claude find/Glob/Grep freeze (kurono.findtest=1).
# musl-static like signal_test; walks /system /usr /home with getdents64 + fstatat.
FINDTEST_SRC      = $(USERPROGS_DIR)/findtest.c
FINDTEST_ELF      = $(BUILD)/userprogs/findtest.elf
FINDTEST_OBJ      = $(BUILD)/userprogs/findtest_user_embed.o
# dynamic musl pie + its libc.so: first real exercise of the ld-kurono dynamic path
DYNTEST_ELF       = $(USERPROGS_DIR)/dyntest.elf
DYNTEST_OBJ       = $(BUILD)/userprogs/dyntest_user_embed.o
MUSL_LIBC_SO      = $(USERPROGS_DIR)/musl_libc.so
MUSL_LIBC_OBJ     = $(BUILD)/userprogs/musl_libc_user_embed.o
# tiny extra .so the dyntest pie depends on - exercises musl loading a non-interp
# library via the new file-backed mmap path
LIBFOO_SO         = $(USERPROGS_DIR)/libfoo.so
LIBFOO_OBJ        = $(BUILD)/userprogs/libfoo_user_embed.o
# libkurono-ui ring-3 apps: the same app source as the kernel build, compiled with g++ against musl
# (no libstdc++: no exceptions, no rtti, kui supplies new/delete) and linked static. the kernel's own
# ui/font.cpp and stb glue go in unchanged, so text matches the in-kernel app pixel for pixel.
KUI_R3_CXX        ?= g++ -specs=/usr/lib/x86_64-linux-musl/musl-gcc.specs
KURONO_APP_ABI   := $(shell sh $(SRC)/../tools/swap/abi_id.sh app)
KURONO_KLD_ABI   := $(shell sh $(SRC)/../tools/swap/abi_id.sh kld)
KUI_R3_FLAGS      = -nostdinc++ -std=c++17 -O2 -fno-exceptions -fno-rtti -fno-threadsafe-statics \
                    -fno-math-errno -fno-stack-protector -fno-use-cxa-atexit -DKUI_BACKEND_WAYLAND -I$(SRC) \
                    -DKURONO_APP_ABI=\"$(KURONO_APP_ABI)\"
KUI_R3_LIB        = $(SRC)/kui/kui_raster.cpp $(SRC)/kui/kui_canvas.cpp $(SRC)/kui/kui_ext.cpp $(SRC)/kui/ring3/kui_wayland.cpp $(SRC)/kui/ring3/kui_rec.cpp $(SRC)/kui/ring3/kui_uitext.cpp \
                    $(SRC)/kui/ring3/kui_r3_text.cpp $(SRC)/kui/ring3/kui_r3_audio.cpp \
                    $(SRC)/kui/ring3/kui_r3_launch.cpp \
                    $(SRC)/ui/font.cpp $(SRC)/ui/emoji.cpp $(SRC)/third_party/stb_truetype_glue.cpp
# every header an app can reach: a stale Settings or Files on the partition is worse
# than a rebuild too many.
KUI_R3_DEPS       = $(KUI_R3_LIB) $(wildcard $(SRC)/kui/*.h $(SRC)/kui/ring3/*.h $(SRC)/ui/*.h $(SRC)/apps/*.h $(SRC)/system/*.h $(SRC)/media/*.h $(SRC)/kernel/tz.h) $(BUILD)/.abi_stamp
KUI_CALC_ELF      = $(BUILD)/userprogs/kui_calculator.elf
KUI_CALC_OBJ      = $(BUILD)/userprogs/kui_calculator_user_embed.o
KUI_CLOCK_ELF     = $(BUILD)/userprogs/kui_clock.elf
KUI_CLOCK_OBJ     = $(BUILD)/userprogs/kui_clock_user_embed.o
KUI_EDITOR_ELF    = $(BUILD)/userprogs/kui_texteditor.elf
KUI_EDITOR_OBJ    = $(BUILD)/userprogs/kui_texteditor_user_embed.o
KUI_FILES_ELF     = $(BUILD)/userprogs/kui_files.elf
KUI_FILES_OBJ     = $(BUILD)/userprogs/kui_files_user_embed.o
KUI_TASKMGR_ELF   = $(BUILD)/userprogs/kui_taskmgr.elf
KUI_TASKMGR_OBJ   = $(BUILD)/userprogs/kui_taskmgr_user_embed.o
KUI_MEDIA_ELF     = $(BUILD)/userprogs/kui_mediaplayer.elf
KUI_MEDIA_OBJ     = $(BUILD)/userprogs/kui_mediaplayer_user_embed.o
KUI_DENJI_ELF     = $(BUILD)/userprogs/kui_denji.elf
KUI_DENJI_OBJ     = $(BUILD)/userprogs/kui_denji_user_embed.o
KUI_TERM_ELF      = $(BUILD)/userprogs/kui_terminal.elf
KUI_TERM_OBJ      = $(BUILD)/userprogs/kui_terminal_user_embed.o
KUI_SETTINGS_ELF  = $(BUILD)/userprogs/kui_settings.elf
KUI_SETTINGS_OBJ  = $(BUILD)/userprogs/kui_settings_user_embed.o
KUI_INSTALLER_ELF = $(BUILD)/userprogs/kui_installer.elf
# the store toolkit test card (kurono.kuitest=store): png/jpeg decode + cache (kui_image.cpp) on top of the kui library
# the camera: ring 3 only, v4l2 capture to jpg and kvid, /system/apps/camera
KUI_CAMERA_ELF    = $(BUILD)/userprogs/kui_camera.elf
KUI_CAMERA_OBJ    = $(BUILD)/userprogs/kui_camera_user_embed.o
KUI_R3_CAMERA_SRC = $(SRC)/apps/camera_app.cpp $(SRC)/apps/camera_capture.cpp $(SRC)/apps/camera_media.cpp \
                    $(SRC)/third_party/stb_image_glue.cpp
KUI_STORETEST_ELF = $(BUILD)/userprogs/kui_storetest.elf
KUI_STORETEST_OBJ = $(BUILD)/userprogs/kui_storetest_user_embed.o
KUI_INSTALLER_OBJ = $(BUILD)/userprogs/kui_installer_user_embed.o
# the audio window needs the codec registry (wav/mp3/aac/flac/mp4); the video player needs the
# kvid/mp4/h264/aac parsers and stb_image for the jpeg frames.
KUI_R3_MEDIA_SRC  = $(SRC)/apps/media_player.cpp $(SRC)/apps/media_audio.cpp $(SRC)/apps/media_video.cpp
KUI_R3_DENJI_SRC  = $(SRC)/apps/denji_app.cpp $(SRC)/apps/media_text.cpp \
                    $(SRC)/media/video_player.cpp $(SRC)/media/kvid.cpp \
                    $(SRC)/media/mp4_demux.cpp $(SRC)/media/h264_parse.cpp \
                    $(SRC)/media/aac_parse.cpp $(SRC)/third_party/stb_image_glue.cpp
# the settings shell, the control kit and every page source, unchanged.
KUI_R3_SETTINGS_SRC = $(SRC)/apps/settings_r3_main.cpp $(SRC)/apps/system_settings.cpp \
                    $(SRC)/apps/settings_kit.cpp $(SRC)/apps/settings_avatar.cpp $(SRC)/apps/settings_mod_touchpad.cpp \
                    $(SRC)/apps/settings_mod_a11y.cpp $(SRC)/apps/settings_mod_about.cpp \
                    $(SRC)/apps/settings_mod_audio.cpp $(SRC)/apps/settings_mod_devices.cpp \
                    $(SRC)/apps/settings_mod_display.cpp $(SRC)/apps/settings_mod_linux.cpp \
                    $(SRC)/apps/settings_mod_network.cpp $(SRC)/apps/settings_mod_personalize.cpp \
                    $(SRC)/apps/settings_mod_power.cpp \
                    $(SRC)/apps/settings_mod_security.cpp $(SRC)/apps/settings_mod_storage.cpp $(SRC)/apps/settings_mod_backup.cpp \
                    $(SRC)/apps/settings_mod_system.cpp $(SRC)/apps/settings_mod_language.cpp \
                    $(SRC)/apps/settings_mod_shortcuts.cpp \
                    $(SRC)/apps/settings_mod_notifications.cpp \
                    $(SRC)/apps/settings_mod_search.cpp \
                    $(SRC)/apps/settings_mod_multitasking.cpp \
                    $(SRC)/apps/settings_mod_bluetooth.cpp \
                    $(SRC)/kernel/tz.cpp \
                    $(SRC)/apps/settings_mod_apps.cpp \
                    $(SRC)/apps/settings_mod_privacy.cpp $(SRC)/apps/settings_mod_printers.cpp
USERPROG_OBJS     = $(KUI_CAMERA_OBJ) $(KUI_STORETEST_OBJ) $(KUI_CALC_OBJ) $(KUI_CLOCK_OBJ) $(KUI_EDITOR_OBJ) $(KUI_FILES_OBJ) $(KUI_TASKMGR_OBJ) $(KUI_MEDIA_OBJ) $(KUI_DENJI_OBJ) $(KUI_TERM_OBJ) $(KUI_SETTINGS_OBJ) $(KUI_INSTALLER_OBJ) $(HELLO_USER_OBJ) $(HELLO_X64_OBJ) $(HELLO_MUSL_OBJ) $(KPY_OBJ) $(FFMPEG_OBJ) $(WLSHM_OBJ) $(PTHREAD_OBJ) $(SIGNAL_OBJ) $(SLEEPTEST_OBJ) $(FDTEST_OBJ) $(IRQLAT_OBJ) $(POLLRESTART_OBJ) $(SYSBENCH_OBJ) $(SMPSCALE_OBJ) $(SPAWNTEST_OBJ) $(OPENTEST_OBJ) $(SHMTEST_OBJ) $(IPCTEST_OBJ) $(LOTEST_OBJ) $(FPUSTRESS_OBJ) $(STATXTEST_OBJ) $(MMAPREUSE_OBJ) $(KLDBENCH_OBJ) $(KLDACPI_OBJ) $(KLDI2CHID_OBJ) $(UATEST_OBJ) $(AUDIOD_OBJ) $(KPRINT_OBJ) $(KVCP_OBJ) $(KWPD_OBJ) $(KAUDIO_OBJ) $(KENTEST_OBJ) $(BTKEYTEST_OBJ) $(MEMTEST_OBJ) $(KMEMALLOC_OBJ) $(ECHILDTEST_OBJ) $(VFX_OBJ) $(EXT4TEST_OBJ) $(MMAPTEST_OBJ) $(CHURN_OBJ) $(KSHTEST_OBJ) $(FINDTEST_OBJ) $(KSHRUN_OBJ) $(KXFER_OBJ) $(BBOX_OBJ) $(BASH_OBJ) $(GIT_OBJ) $(GITHTTP_OBJ) $(CURL_OBJ) $(DSAI_OBJ) $(DSAI_KEY_OBJ) $(KFETCH_OBJ) $(KAPK_OBJ) $(GUESTKIT_OBJ) $(OWNKIT_OBJ) $(RTOOLS_OBJ) $(KLDE1K_OBJ) $(KLD8139_OBJ) $(KLD1000_OBJ) $(KLDIGB_OBJ) $(KLDPCNT_OBJ) $(KLDNE2K_OBJ) $(KLDVMX_OBJ) $(KLDVIRT_OBJ) $(KLDVBLK_OBJ) $(KLDUSB_OBJ) $(KLDUSBS_OBJ) $(KLDUBNET_OBJ) $(KLDAHCI_OBJ) $(KLDDCIRRUS_OBJ) $(KLDBOCHS_OBJ) $(KLDI915_OBJ) $(KLDSNDHDA_OBJ) $(KLDVGPU_OBJ) $(KLDSNDUSB_OBJ) $(KLDUSBSER_OBJ) $(KLDHWSIM_OBJ) $(DYNTEST_OBJ) $(MUSL_LIBC_OBJ) $(LIBFOO_OBJ) $(PROCTEST_OBJ) $(LIMTEST_OBJ) $(PULSEFUZZ_OBJ) $(DBUSFUZZ_OBJ) $(WLFUZZ_OBJ) $(DVTEST_OBJ) $(FREEZEBUSY_OBJ) $(NLTEST_OBJ) $(MICTEST_OBJ) $(KCASTTEST_OBJ)
# KURONO_PACK_USERPROGS=1 (the default, above): keep the big user programs (bash,
# git, curl, musl libc and the ring-3 kui apps) on the KURONO partition instead of
# in .rodata. KURONO_PACK_USERPROGS=0 links them again; that build also writes a
# missing copy out to the partition on first use, so a later pack build finds it.
ifeq ($(KURONO_PACK_KLDACPI),1)
USERPROG_OBJS := $(filter-out $(KLDACPI_OBJ),$(USERPROG_OBJS))
endif
ifeq ($(KURONO_PACK_USERPROGS),1)
USERPROG_OBJS := $(filter-out $(KUI_STORETEST_OBJ) $(BASH_OBJ) $(GIT_OBJ) $(GITHTTP_OBJ) $(CURL_OBJ) $(MUSL_LIBC_OBJ) \
                 $(KUI_CALC_OBJ) $(KUI_CLOCK_OBJ) $(KUI_EDITOR_OBJ) $(KUI_FILES_OBJ) $(KUI_TASKMGR_OBJ) \
                 $(KUI_MEDIA_OBJ) $(KUI_DENJI_OBJ) $(KUI_TERM_OBJ) $(KUI_SETTINGS_OBJ) \
                 $(KUI_INSTALLER_OBJ) $(KUI_CAMERA_OBJ),$(USERPROG_OBJS))
endif
USERPROG_OBJS += $(KLDAPITEST_OBJ)
USERPROG_OBJS += $(KLDIWL_OBJ)

# KURONO_SLIM=1 drops the big optional blobs from the kernel image. In one measured boot,
# 72% of the time (21.4 s of 29.7 s) went to grub loading the kernel before the cpu ran a
# single instruction. .text is only 2.2MB, but the image is 79MB because about 52MB of assets
# are objcopy'd into .rodata, and grub loads every PT_LOAD byte at about 3.7MB/s over
# qemu's atapi pio path.
#
# Everything dropped here is declared __attribute__((weak)) with a Has*() null guard at its
# use site (embedded_media.h, embedded_userprogs.h, alpine_data.h). The link succeeds and
# the features degrade instead of breaking:
#   demo videos     ~12.9MB   the media player finds no clip
#   alpine guest    ~22.9MB   the hypervisor has no built-in guest image
#   kpython         ~8.3MB    no built-in python interpreter
# Fonts, xkb and nss libs are kept on purpose, because firefox needs them.
ifeq ($(KURONO_SLIM),1)
MEDIA_OBJS    := $(filter-out $(DENJI_MP4_OBJ) $(DENJI_KVID_OBJ) $(SSSTIK_MP4_OBJ) $(SSSTIK_KVID_OBJ),$(MEDIA_OBJS))
ALPINE_OBJS   :=
DEBIAN_OBJS   :=
USERPROG_OBJS := $(filter-out $(KPY_OBJ),$(USERPROG_OBJS))
endif

# on-demand assets (default): the big optional payloads are NOT linked into
# the kernel any more. they ship as root files on the KURONO partition (make pack
# puts them in ../build/pack) and system/kasset.cpp loads each on first use.
# KURONO_EMBED_ALL=1 links them in like before.
ifneq ($(KURONO_EMBED_ALL),1)
MEDIA_OBJS    := $(filter-out $(DENJI_MP4_OBJ) $(DENJI_KVID_OBJ) $(SSSTIK_MP4_OBJ) $(SSSTIK_KVID_OBJ),$(MEDIA_OBJS))
ALPINE_OBJS   :=
USERPROG_OBJS := $(filter-out $(KPY_OBJ) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDI2CHID_OBJ)) $(FFMPEG_OBJ) $(RTOOLS_OBJ) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDE1K_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLD8139_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLD1000_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDIGB_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDPCNT_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDNE2K_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDVMX_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDVIRT_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDVBLK_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDUSB_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDUSBS_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDUBNET_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDAHCI_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDAPITEST_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDIWL_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDDCIRRUS_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDBOCHS_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDI915_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDSNDHDA_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDVGPU_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDSNDUSB_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDUSBSER_OBJ)) $(if $(filter 1,$(KURONO_KLD_EMBED)),,$(KLDHWSIM_OBJ)),$(USERPROG_OBJS))
endif
# the installer kernel (kurono.elf, the iso's "Install Kurono" entry) links the
# pack payloads back in, plus the recovery toolbox: a session from the cd has
# git, bash, the firefox runtime and the rescue tools with no KURONO partition,
# and its installer writes them as root files onto the new partition
# (installer_disk.cpp), so the installed slim kurono_base.elf finds them.
KPACK_FULL_CAND = $(FFMPEG_OBJ) $(BASH_OBJ) $(GIT_OBJ) $(GITHTTP_OBJ) $(CURL_OBJ) $(MUSL_LIBC_OBJ) \
                  $(KUI_CALC_OBJ) $(KUI_CLOCK_OBJ) $(KUI_EDITOR_OBJ) $(KUI_FILES_OBJ) $(KUI_TASKMGR_OBJ) \
                  $(KUI_MEDIA_OBJ) $(KUI_DENJI_OBJ) $(KUI_TERM_OBJ) $(KUI_SETTINGS_OBJ) \
                  $(KUI_INSTALLER_OBJ) $(KUI_CAMERA_OBJ) $(KLDACPI_OBJ) $(KLKL_OBJ) $(RTOOLS_OBJ) \
                  $(if $(wildcard $(XKB_TAR_BIN)),$(XKB_TAR_OBJ)) $(if $(wildcard $(FONTS_TAR_BIN)),$(FONTS_TAR_OBJ)) \
                  $(if $(wildcard $(NSSLIBS_TAR_BIN)),$(NSSLIBS_TAR_OBJ)) $(if $(wildcard $(ICU_DAT_BIN)),$(ICU_DAT_OBJ)) \
                  $(if $(wildcard $(PIXBUF_BIN)),$(PIXBUF_OBJ)) $(if $(wildcard $(PRINTRT_TAR)),$(PRINTRT_OBJ)) \
                  $(KCASTD_OBJ) $(KPW_OBJ) $(KCASTCLI_OBJ) $(FFAVC_OBJ) $(FFAVU_OBJ) \
                  $(DRVSET_OBJ) $(FAULT_PIC_OBJS) $(EMOJI_OBJS)
USERPROG_OBJS += $(XDGOPEN_OBJ)
KPACK_FULL_OBJS = $(filter-out $(MEDIA_OBJS) $(USERPROG_OBJS),$(KPACK_FULL_CAND))
# the setup's background clips (system/setup_screen.cpp): the kvid loops of the girl in the grass
# (every page) and the man under the bridge (the account step), each at 2560x1600, cropped and scaled
# at play time for other screens. Only the installer kernel links them, and only those that are
# present.
SETUP_KVID_DIR ?= $(SRC)/assets/setup
SETUP_KVID_NAMES = setup_g2560x1600 setup_b2560x1600
ifneq ($(KURONO_SETUP_VIDEO),0)
SETUP_KVID_OBJS = $(foreach n,$(SETUP_KVID_NAMES),$(if $(wildcard $(SETUP_KVID_DIR)/$(n).kvd),$(BUILD)/setup/$(n).o))
endif
# KURONO_KLD_EMBED=1 keeps the KLD driver container linked in even in the default
# on-demand build, for vm tests that boot from a cd with no KURONO partition.

# Flags
CXXFLAGS = -std=c++17 -ffreestanding -O2 -Wall -Wextra -fno-exceptions \
           -fno-rtti -fno-stack-protector -fno-use-cxa-atexit \
           -mno-red-zone -m64 -mcmodel=large -fno-pie -I$(SRC) -g

ASFLAGS  = -f elf64
LDFLAGS  = -T $(SRC)/boot/kurono_linker.ld -nostdlib -no-pie -lgcc

# Source files
# NOTE: Run 'make' from inside the src/ directory
# Assembly (boot)
ASM_SRCS = $(SRC)/boot/kurono_boot.asm \
		   $(SRC)/kernel/userspace_entry.asm \
           $(SRC)/hal/isr_stubs.asm \
           $(SRC)/hal/syscall_entry.asm \
           $(SRC)/proc/switch_to.asm \
           $(SRC)/boot/ws_trampoline.asm \
           $(SRC)/boot/s3_cpu.asm

# C++ sources - listed in dependency order for clarity
CXX_SRCS = \
    $(SRC)/kernel/types.cpp \
    $(SRC)/kernel/pci.cpp \
    $(SRC)/kernel/heap.cpp \
    $(SRC)/kernel/pmm.cpp \
    $(SRC)/kernel/buddy.cpp \
    $(SRC)/kernel/slab.cpp \
    $(SRC)/kernel/vmm.cpp \
    $(SRC)/kernel/kmemx_lz4.cpp \
    $(SRC)/kernel/kmemx_pool.cpp \
    $(SRC)/kernel/kmemx.cpp \
    $(SRC)/kernel/kmemx_process.cpp \
    $(SRC)/kernel/kmemx_config.cpp \
    $(SRC)/kernel/kmemx_test.cpp \
    $(SRC)/kernel/memcensus.cpp \
    $(SRC)/kernel/taskmem.cpp \
    $(SRC)/kernel/memacct.cpp \
    $(SRC)/kernel/oom_guard.cpp \
    $(SRC)/kernel/memboot.cpp \
    $(SRC)/kernel/kdf.cpp \
    $(SRC)/kernel/kdf_test.cpp \
    $(SRC)/kernel/udf.cpp \
    $(SRC)/kernel/kld_broker.cpp \
    $(SRC)/kernel/kld_ioapic.cpp \
    $(SRC)/kernel/kld_input.cpp \
    $(SRC)/kernel/kld_touch.cpp \
    $(SRC)/kernel/kld_touch_check.cpp \
    $(SRC)/kernel/tp_engine_unit.cpp \
    $(SRC)/ui/touch_ui.cpp \
    $(SRC)/kernel/kld_bt.cpp \
    $(SRC)/kernel/kld_acpi_events.cpp \
    $(SRC)/kernel/kld_net.cpp \
    $(SRC)/kernel/kld_audio.cpp \
    $(SRC)/kernel/kld_disk.cpp \
    $(SRC)/kernel/kld_supervisor.cpp \
    $(SRC)/kernel/kcrash.cpp \
    $(SRC)/kernel/mkfs_runner.cpp \
    $(SRC)/kernel/dbgwatch.cpp \
    $(SRC)/kernel/kscreen.cpp \
    $(SRC)/kernel/irp.cpp \
    $(SRC)/kernel/kexec.cpp \
	$(SRC)/kernel/userspace.cpp \
	$(SRC)/kernel/elf_loader.cpp \
    $(SRC)/kernel/time.cpp \
    $(SRC)/kernel/tz.cpp \
    $(SRC)/apps/clock_ui_kernel.cpp \
    $(SRC)/kernel/kvdso.cpp \
	$(SRC)/kernel/panic.cpp \
	$(SRC)/kernel/guard_test.cpp \
    $(SRC)/kernel/hrtimer.cpp \
    $(SRC)/hal/hal.cpp \
    $(SRC)/drivers/serial.cpp \
    $(SRC)/drivers/display.cpp \
    $(SRC)/drivers/graphics.cpp \
    $(SRC)/drivers/outputs.cpp \
    $(SRC)/drivers/bga.cpp \
    $(SRC)/drivers/timer.cpp \
    $(SRC)/drivers/keyboard.cpp \
    $(SRC)/drivers/mouse.cpp \
    $(SRC)/drivers/rtc.cpp \
    $(SRC)/proc/scheduler.cpp \
    $(SRC)/proc/smp.cpp \
    $(SRC)/proc/stallrec.cpp \
    $(SRC)/proc/lockcheck.cpp \
    $(SRC)/proc/stress.cpp \
    $(SRC)/proc/kernel_processes.cpp \
    $(SRC)/fs/vfs.cpp \
    $(SRC)/fs/kvfs.cpp \
    $(SRC)/fs/mount_table.cpp \
    $(SRC)/fs/vfs_walk.cpp \
    $(SRC)/fs/persist.cpp \
    $(SRC)/fs/kfs.cpp \
    $(SRC)/fs/kfs_next.cpp \
    $(SRC)/fs/kfs_bench.cpp \
    $(SRC)/fs/ext4_bench.cpp \
    $(SRC)/fs/ext4_mkfs.cpp \
    $(SRC)/fs/datafs.cpp \
    $(SRC)/fs/vol_copy.cpp \
    $(SRC)/fs/ext4_part.cpp \
    $(SRC)/fs/fat32_bench.cpp \
	$(SRC)/fs/fat32.cpp \
    $(SRC)/shell/shell.cpp \
    $(SRC)/shell/linux_cmds.cpp \
    $(SRC)/shell/windows_cmds.cpp \
    $(SRC)/kcl/kcl.cpp \
    $(SRC)/kcl/kcl_test.cpp \
    $(SRC)/security/ken.cpp \
    $(SRC)/security/ksa.cpp \
    $(SRC)/security/admin.cpp \
    $(SRC)/security/kcrypto.cpp \
    $(SRC)/security/ed25519.cpp \
    $(SRC)/net/wifi_store.cpp \
    $(SRC)/packages/pkgmgr.cpp \
    $(SRC)/packages/kpkg_repo.cpp \
    $(SRC)/store/store_installed.cpp $(SRC)/store/store_vm.cpp $(SRC)/store/store_test.cpp \
    $(SRC)/packages/kpkg_selftest.cpp \
    $(SRC)/store/store_catalog.cpp \
    $(SRC)/net/network.cpp \
    $(SRC)/media/mediadecoder.cpp \
    $(SRC)/ui/font.cpp \
    $(SRC)/ui/emoji.cpp \
    $(SRC)/ui/emoji_kernel.cpp \
    $(SRC)/ui/text_layout.cpp \
    $(SRC)/ui/ui_elements.cpp \
    $(SRC)/ui/kss.cpp \
    $(SRC)/ui/theme_shell.cpp \
    $(SRC)/ui/theme_wall.cpp \
    $(SRC)/ui/theme_art.cpp \
    $(SRC)/ui/theme_tour.cpp \
    $(SRC)/ui/app_icons.cpp \
    $(SRC)/ui/gui.cpp \
    $(SRC)/ui/gui_lock.cpp \
    $(SRC)/ui/lockscreen.cpp \
    $(SRC)/ui/lock_fx.cpp \
    $(SRC)/ui/window_manager.cpp \
    $(SRC)/ui/workspaces.cpp \
    $(SRC)/ui/wm_motion.cpp \
    $(SRC)/ui/snap_assist.cpp \
    $(SRC)/ui/boot_anim.cpp \
    $(SRC)/ui/style.cpp \
    $(SRC)/ui/theme.cpp \
    $(SRC)/ui/theme_switch.cpp $(SRC)/ui/uitext.cpp \
    $(SRC)/ui/theme_window.cpp \
    $(SRC)/ui/modern_draw.cpp \
    $(SRC)/ui/blit_simd.cpp \
    $(SRC)/ui/desktop.cpp \
    $(SRC)/ui/kcast.cpp \
    $(SRC)/ui/ui_assets.cpp \
    $(SRC)/kernel/logo_data.cpp \
    $(SRC)/ui/control_center.cpp \
    $(SRC)/ui/battery_menu.cpp \
    $(SRC)/ui/battery_critical.cpp \
    $(SRC)/ui/night_light.cpp \
    $(SRC)/ui/magnifier.cpp \
    $(SRC)/ui/mag_lens.cpp \
    $(SRC)/ui/file_browser.cpp \
    $(SRC)/ui/notification.cpp \
    $(SRC)/ui/osd_view.cpp \
    $(SRC)/system/alarm_service.cpp \
    $(SRC)/store/app_sandbox.cpp \
    $(SRC)/store/store_native.cpp \
    $(SRC)/store/store_service.cpp \
    $(SRC)/ui/perf_hud.cpp \
    $(SRC)/ui/frame_pacer.cpp \
    $(SRC)/ui/gfx_bench.cpp \
    $(SRC)/ui/gfx_trace.cpp \
    $(SRC)/ui/fluid_bench.cpp \
    $(SRC)/ui/frame_cost.cpp \
    $(SRC)/ui/drag_log.cpp \
    $(SRC)/ui/live_wallpaper.cpp \
    $(SRC)/ui/gfx_oracle.cpp \
    $(SRC)/ui/clipboard_ui.cpp \
    $(SRC)/ui/emoji_picker.cpp \
    $(SRC)/ui/search_panel.cpp \
    $(SRC)/apps/calculator.cpp \
    $(SRC)/apps/clock.cpp \
    $(SRC)/apps/store.cpp \
    $(SRC)/apps/debug_mode.cpp $(SRC)/apps/workshop.cpp \
    $(SRC)/system/debug_tests.cpp \
    $(SRC)/apps/clock_ring.cpp \
    $(SRC)/apps/installer_app.cpp \
    $(SRC)/kui/kui_raster.cpp \
    $(SRC)/kui/kui_canvas.cpp \
    $(SRC)/kui/kui_ext.cpp \
    $(SRC)/kui/kui_image.cpp \
    $(SRC)/kui/kui_kernel.cpp \
    $(SRC)/kui/kui_launch.cpp \
    $(SRC)/apps/terminal.cpp \
    $(SRC)/apps/file_manager.cpp \
    $(SRC)/apps/text_editor.cpp \
    $(SRC)/apps/settings.cpp \
    $(SRC)/apps/system_settings.cpp \
    $(SRC)/apps/settings_kit.cpp \
    $(SRC)/apps/settings_mod_display.cpp \
    $(SRC)/apps/settings_mod_about.cpp \
    $(SRC)/apps/settings_avatar.cpp \
    $(SRC)/system/display_change.cpp \
    $(SRC)/apps/settings_mod_touchpad.cpp \
    $(SRC)/apps/settings_mod_audio.cpp \
    $(SRC)/apps/settings_mod_devices.cpp \
    $(SRC)/apps/settings_drivers.cpp \
    $(SRC)/apps/settings_mod_network.cpp \
    $(SRC)/apps/settings_mod_language.cpp \
    $(SRC)/apps/settings_mod_shortcuts.cpp \
    $(SRC)/apps/settings_mod_notifications.cpp \
    $(SRC)/apps/settings_mod_search.cpp \
    $(SRC)/apps/settings_mod_multitasking.cpp \
    $(SRC)/apps/settings_mod_bluetooth.cpp \
    $(SRC)/ui/ws_overview.cpp \
    $(SRC)/ui/kcast_picker.cpp \
    $(SRC)/apps/settings_mod_power.cpp \
    $(SRC)/apps/settings_mod_storage.cpp \
    $(SRC)/apps/settings_mod_backup.cpp \
    $(SRC)/apps/settings_mod_personalize.cpp \
    $(SRC)/apps/settings_mod_a11y.cpp \
    $(SRC)/apps/settings_mod_security.cpp \
    $(SRC)/apps/settings_mod_system.cpp \
    $(SRC)/apps/settings_mod_apps.cpp \
    $(SRC)/apps/settings_mod_printers.cpp \
    $(SRC)/apps/settings_mod_linux.cpp \
    $(SRC)/apps/settings_mod_privacy.cpp \
    $(SRC)/apps/task_manager.cpp \
    $(SRC)/apps/browser.cpp \
    $(SRC)/apps/media_player.cpp \
    $(SRC)/apps/media_audio.cpp \
    $(SRC)/apps/kui_audio_kernel.cpp \
    $(SRC)/apps/denji_app.cpp \
    $(SRC)/apps/media_text.cpp \
    $(SRC)/apps/python_interp.cpp \
    $(SRC)/apps/kj.cpp \
    $(SRC)/apps/kj_test.cpp \
    $(SRC)/drivers/audio.cpp \
    $(SRC)/system/input_manager.cpp \
    $(SRC)/system/clipboard.cpp \
    $(SRC)/system/screenshot.cpp \
    $(SRC)/system/png_encode.cpp \
	$(SRC)/system/conduit.cpp \
	$(SRC)/system/logging.cpp \
	$(SRC)/system/kinit.cpp \
	$(SRC)/system/kinit_kservice.cpp \
	$(SRC)/system/power.cpp \
	$(SRC)/system/systemd_compat.cpp \
	$(SRC)/system/kpkg_daemon.cpp \
	$(SRC)/system/claude_host.cpp \
	$(SRC)/system/opencode_host.cpp \
	$(SRC)/system/klkl_client.cpp \
	$(SRC)/system/agent_tools.cpp $(SRC)/system/workagent.cpp \
	$(SRC)/system/ktools.cpp \
	$(SRC)/system/kdriver.cpp \
	$(SRC)/system/devkit.cpp \
	$(SRC)/system/kos.cpp \
	$(SRC)/system/kasset.cpp \
	$(SRC)/system/kswap.cpp \
	$(SRC)/system/limits.cpp \
	$(SRC)/system/print_service.cpp \
	$(SRC)/system/kcast_service.cpp \
	$(SRC)/system/kdaemons.cpp \
	$(SRC)/system/installer.cpp \
	$(SRC)/system/installer_disk.cpp \
	$(SRC)/system/driver_set.cpp \
	$(SRC)/system/gpt_repair.cpp \
	$(SRC)/system/installer_service.cpp \
	$(SRC)/system/setup_screen.cpp \
	$(SRC)/system/setup_screen_v1.cpp \
	$(SRC)/system/setup_state.cpp \
	$(SRC)/system/hw_trial.cpp \
	$(SRC)/system/linux_get.cpp \
	$(SRC)/system/gfx_pack.cpp \
	$(SRC)/system/wifi_fw.cpp \
	$(SRC)/system/kbackup.cpp \
	$(SRC)/system/kbackup_vol.cpp \
	$(SRC)/system/kbackup_exfat.cpp \
	$(SRC)/system/kbackup_test.cpp \
	$(SRC)/system/grub_entry.cpp \
	$(SRC)/system/installer_gui.cpp \
	$(SRC)/system/gpu_driver_installer.cpp \
	$(SRC)/system/system_update.cpp \
	$(SRC)/system/ui_config.cpp \
	$(SRC)/system/settings_service.cpp \
	$(SRC)/system/search_index.cpp \
	$(SRC)/system/vconsole.cpp \
    $(SRC)/tests/test_suite.cpp \
    $(SRC)/linux/kls.cpp \
    $(SRC)/linux/linux_syscall.cpp \
    $(SRC)/linux/ls_mm.cpp \
    $(SRC)/linux/ls_inotify.cpp \
    $(SRC)/linux/ls_netlink.cpp \
    $(SRC)/linux/ls_filemap.cpp \
    $(SRC)/linux/ls_pcache.cpp \
    $(SRC)/linux/ls_e4map.cpp \
    $(SRC)/linux/ls_proc.cpp \
    $(SRC)/linux/ls_proclim.cpp \
    $(SRC)/linux/ls_async.cpp \
    $(SRC)/linux/ls_seccomp.cpp \
    $(SRC)/linux/ls_fs.cpp \
    $(SRC)/linux/ls_ipc.cpp \
    $(SRC)/linux/ls_fifo.cpp \
    $(SRC)/linux/ls_sig.cpp \
    $(SRC)/linux/klkl_mount.cpp \
    $(SRC)/linux/kpty.cpp \
    $(SRC)/apps/vt.cpp \
    $(SRC)/linux/uaccess.cpp \
    $(SRC)/linux/linux_syscall_x64.cpp \
    $(SRC)/linux/ext4.cpp \
    $(SRC)/linux/shared_mount.cpp \
    $(SRC)/linux/user_bridge.cpp \
    $(SRC)/linux/linux_kernel.cpp \
    $(SRC)/linux/linux_signals.cpp \
    $(SRC)/linux/linux_devices.cpp \
    $(SRC)/linux/linux_init.cpp \
    $(SRC)/linux/dual_boot.cpp \
    $(SRC)/linux/linux_netbridge.cpp \
    $(SRC)/linux/linux_loopback.cpp \
    $(SRC)/system/user_mgmt.cpp \
    $(SRC)/system/platform_test.cpp \
    $(SRC)/system/audio_devices.cpp \
    $(SRC)/system/key_layouts.cpp \
    $(SRC)/system/freeze.cpp \
    $(SRC)/system/freezerec.cpp \
    $(SRC)/system/warmswitch.cpp \
    $(SRC)/hyper/load.cpp \
    $(SRC)/hyper/load_ask.cpp \
    $(SRC)/hyper/selftest.cpp \
    $(SRC)/hotswap/hotswap.cpp \
    $(SRC)/hotswap/hold.cpp \
    $(SRC)/hotswap/panel.cpp \
    $(SRC)/hotswap/care.cpp \
    $(SRC)/system/suspend.cpp \
    $(SRC)/system/bootcfg.cpp \
    $(SRC)/system/error_screen.cpp \
    $(SRC)/system/recovery.cpp \
    $(SRC)/system/recovery_ui.cpp \
    $(SRC)/system/fault_screen.cpp \
    $(SRC)/faultscreen/player.cpp \
    $(SRC)/faultscreen/pic.cpp \
    $(SRC)/system/recovery_copy.cpp \
    $(SRC)/system/kernel_slots.cpp \
    $(SRC)/system/sysupdate.cpp \
    $(SRC)/system/laptop_keys.cpp \
    $(SRC)/system/osd.cpp \
    $(SRC)/system/backlight.cpp \
    $(SRC)/system/battery.cpp \
    $(SRC)/system/battery_history.cpp \
    $(SRC)/system/power_saver.cpp \
    $(SRC)/system/screen_power.cpp \
    $(SRC)/third_party/stb_image_glue.cpp \
    $(SRC)/third_party/stb_truetype_glue.cpp \
    $(SRC)/third_party/lwext4_port/lwext4_port.cpp \
    $(SRC)/virt/vmm.cpp \
    $(SRC)/virt/ept.cpp \
    $(SRC)/virt/vmexit.cpp \
    $(SRC)/virt/vcpu_run.cpp \
    $(SRC)/virt/vdevices.cpp \
    $(SRC)/virt/vserial.cpp \
    $(SRC)/virt/vdisk.cpp \
    $(SRC)/virt/guest_mem.cpp \
    $(SRC)/virt/guest_sync.cpp \
    $(SRC)/virt/linux_boot.cpp \
    $(SRC)/virt/mb2_boot.cpp \
    $(SRC)/virt/vi8042.cpp \
    $(SRC)/virt/kloop.cpp \
    $(SRC)/virt/guestctl.cpp \
    $(SRC)/virt/hypervisor.cpp \
    $(SRC)/virt/hvcalls.cpp \
    $(SRC)/virt/iommu.cpp \
    $(SRC)/virt/v9fs.cpp \
    $(SRC)/virt/debian_data.cpp \
    $(SRC)/virt/vpci.cpp \
    $(SRC)/virt/virtio_gpu_host.cpp \
    $(SRC)/virt/virtio_dev.cpp \
    $(SRC)/virt/vblk.cpp \
    $(SRC)/virt/vlapic.cpp \
    $(SRC)/virt/vballoon.cpp \
    $(SRC)/virt/vm_host.cpp \
    $(SRC)/virt/workdisk.cpp $(SRC)/virt/vnvme.cpp $(SRC)/virt/workguest.cpp \
    $(SRC)/virt/cow_disk.cpp \
    $(SRC)/virt/efi_disk.cpp \
    $(SRC)/virt/vefi.cpp \
    $(SRC)/virt/ownlinux.cpp \
    $(SRC)/virt/vcon.cpp \
    $(SRC)/virt/vnet.cpp \
    $(SRC)/virt/wlbridge.cpp \
    $(SRC)/virt/vaudio.cpp \
    $(SRC)/apps/alpine_term.cpp \
    $(SRC)/virt/pci_passthrough.cpp \
    $(SRC)/drivers/nvidia_gpu.cpp \
    $(SRC)/drivers/intel_gpu.cpp \
    $(SRC)/drivers/e1000.cpp \
    $(SRC)/drivers/igc.cpp \
    $(SRC)/drivers/wifi_dev.cpp \
    $(SRC)/drivers/wifi_rtw.cpp \
    $(SRC)/drivers/wifi_ath.cpp \
    $(SRC)/drivers/wifi_iwl.cpp \
    $(SRC)/drivers/wifi_brcm.cpp \
    $(SRC)/drivers/nvme.cpp \
    $(SRC)/drivers/foreign_parts.cpp \
    $(SRC)/drivers/blockdev.cpp \
    $(SRC)/drivers/ahci.cpp \
    $(SRC)/drivers/disklog.cpp \
    $(SRC)/drivers/media_fat.cpp \
    $(SRC)/drivers/hwinfo.cpp \
    $(SRC)/drivers/usb.cpp \
    $(SRC)/drivers/usb_audio.cpp \
    $(SRC)/drivers/usb_bridge.cpp \
    $(SRC)/drivers/hda.cpp \
    $(SRC)/drivers/virtio_gpu.cpp \
    $(SRC)/drivers/display_mgr.cpp \
    $(SRC)/drivers/amd_gpu.cpp \
    $(SRC)/drivers/ac97.cpp \
    $(SRC)/drivers/audio_dma.cpp \
    $(SRC)/drivers/audio_format.cpp \
    $(SRC)/drivers/audio_mixer.cpp \
    $(SRC)/drivers/audio_apps.cpp \
    $(SRC)/drivers/audio_server.cpp \
    $(SRC)/drivers/audio_r3.cpp \
    $(SRC)/drivers/audio_wav.cpp \
    $(SRC)/drivers/audio_backend_sb16.cpp \
    $(SRC)/drivers/audio_backend_ac97.cpp \
    $(SRC)/drivers/audio_backend_hda.cpp \
    $(SRC)/drivers/audio_backend_pcspk.cpp \
    $(SRC)/drivers/audio_backend_kld.cpp \
    $(SRC)/drivers/audio_backend.cpp \
    $(SRC)/drivers/gpu_probe.cpp \
    $(SRC)/drivers/intel_display_probe.cpp \
    $(SRC)/drivers/intel_dp_aux.cpp \
    $(SRC)/drivers/dp_edid_decode.cpp \
    $(SRC)/drivers/intel_dp_lt.cpp \
    $(SRC)/drivers/intel_modeset_calc.cpp \
    $(SRC)/drivers/intel_modeset.cpp \
    $(SRC)/drivers/intel_accel.cpp \
    $(SRC)/drivers/intel_flip.cpp \
    $(SRC)/drivers/intel_gt_calc.cpp \
    $(SRC)/drivers/intel_gt.cpp \
    $(SRC)/drivers/cpu_detect.cpp \
    $(SRC)/media/mp3_decoder.cpp \
    $(SRC)/media/codec.cpp \
    $(SRC)/media/mp4_demux.cpp \
    $(SRC)/media/h264_parse.cpp \
    $(SRC)/media/aac_parse.cpp \
    $(SRC)/media/kvid.cpp \
    $(SRC)/media/video_player.cpp \
    $(SRC)/net/tcpip.cpp \
    $(SRC)/net/dhcp.cpp \
    $(SRC)/net/sntp.cpp \
    $(SRC)/net/tuntap.cpp \
    $(SRC)/net/ipv6.cpp \
    $(SRC)/net/ipv6_core.cpp \
    $(SRC)/net/netfilter.cpp \
    $(SRC)/net/unix_socket.cpp \
    $(SRC)/net/wifi_crypto.cpp \
    $(SRC)/net/ieee80211.cpp \
    $(SRC)/net/ieee80211_test.cpp \
    $(SRC)/proc/cgroup.cpp \
    $(SRC)/drivers/tpm.cpp \
    $(SRC)/drivers/pulse_server.cpp \
    $(SRC)/hal/cpufreq.cpp \
    $(SRC)/ui/wayland_server.cpp \
    $(SRC)/system/runtime_layout.cpp \
    $(SRC)/system/dbus_server.cpp \
    $(SRC)/apps/firefox_launcher.cpp \
    $(SRC)/linux/ld_kurono.cpp \
    $(SRC)/linux/gl_support.cpp \
    $(SRC)/linux/linux_drivers.cpp \
    $(SRC)/kernel/mmap_runner.cpp \
    $(SRC)/kernel/datafs_runner.cpp \
    $(SRC)/kernel/kvfs_test.cpp \
    $(SRC)/kernel/kurono_kernel.cpp

# KLD auto-match table (kurono.kld=auto)
# kld/tools/gen_match_table.sh writes this from each built family's own pci
# id table. absent in a default build; kld_auto.cpp then carries an empty
# table and auto does nothing.
CXX_SRCS += $(SRC)/kernel/kld_auto.cpp
CXX_SRCS += $(SRC)/kernel/kld_wifi_auto.cpp
CXX_SRCS += $(SRC)/kernel/kld_display.cpp
# kld_dri.cpp is compiled twice, one /dev/dri server per gpu, see kld_dri_two.cpp.
CXX_SRCS += $(SRC)/kernel/kld_dri_a.cpp $(SRC)/kernel/kld_dri_b.cpp $(SRC)/kernel/kld_dri_two.cpp
CXX_SRCS += $(SRC)/linux/dri_dev.cpp
CXX_SRCS += $(SRC)/kernel/kld_v4l2.cpp $(SRC)/linux/video_dev.cpp $(SRC)/ui/camera_prompt.cpp $(SRC)/kernel/camera.cpp $(SRC)/linux/privacy.cpp $(SRC)/linux/privacy_test.cpp
CXX_SRCS += $(SRC)/linux/dri_sysfs.cpp
CXX_SRCS += $(SRC)/linux/gpu_env.cpp $(SRC)/linux/gpu_prime.cpp
CXX_SRCS += $(SRC)/linux/gpu_test.cpp
CXX_SRCS += $(SRC)/kernel/kld_fwcfg.cpp
CXX_SRCS += $(SRC)/kernel/kld_reset.cpp
CXX_SRCS += $(SRC)/kernel/kld_iommu.cpp $(SRC)/kernel/kld_iommu_vtd.cpp $(SRC)/kernel/kld_iommu_hyper.cpp $(SRC)/kernel/kld_iommu_amd.cpp $(SRC)/drivers/stick_log.cpp
CXX_SRCS += $(SRC)/kernel/kld_nvidia.cpp
CXX_SRCS += $(SRC)/kernel/kld_igpu.cpp
CXX_SRCS += $(SRC)/kernel/kld_igpu_test.cpp
CXX_SRCS += $(SRC)/kernel/kld_gpu_auto.cpp
CXX_SRCS += $(SRC)/kernel/kld_fw.cpp
CXX_SRCS += $(SRC)/kernel/kld_model.cpp
CXX_SRCS += $(SRC)/kernel/mount_runner.cpp
# the match-table rule below would otherwise be the first rule, so a plain
# `make` in a tree with no kld/build stopped on it
.DEFAULT_GOAL := all
KLD_MATCH_SRC = $(abspath $(SRC)/../kld/build/kld_match_table.cpp)
KLD_MATCH_OBJ = $(BUILD)/kld_match_table.o
# a driver container embedded without its generated match table would boot
# with an empty family table: no auto match and no msi-x table page exception.
# fail the build instead. the kld Makefile generates the table in the same
# "all" step that builds each container.
KLD_EMBED_ELF = $(wildcard $(USERPROGS_DIR)/kld_e1000e.elf) \
                $(wildcard $(USERPROGS_DIR)/kld_rtl8139.elf) \
                $(wildcard $(USERPROGS_DIR)/kld_e1000.elf) \
                $(wildcard $(USERPROGS_DIR)/kld_igb.elf) \
                $(wildcard $(USERPROGS_DIR)/kld_virtio_net.elf) \
                $(wildcard $(USERPROGS_DIR)/kld_virtio_blk.elf) \
                 $(wildcard $(USERPROGS_DIR)/kld_usbxhci.elf) \
                 $(wildcard $(USERPROGS_DIR)/kld_usb_storage.elf) \
                 $(wildcard $(USERPROGS_DIR)/kld_usbnet.elf) \
                 $(wildcard $(USERPROGS_DIR)/kld_ahci.elf) \
                $(wildcard $(USERPROGS_DIR)/kld_iwlwifi.elf) \
                $(wildcard $(USERPROGS_DIR)/kld_drmcirrus.elf) \
                $(wildcard $(USERPROGS_DIR)/kld_bochs.elf) \
                $(wildcard $(USERPROGS_DIR)/kld_i915.elf) \
                $(wildcard $(USERPROGS_DIR)/kld_sndhda.elf) \
                $(wildcard $(USERPROGS_DIR)/kld_virtio_gpu.elf) \
                $(wildcard $(USERPROGS_DIR)/kld_sndusb.elf) \
                $(wildcard $(USERPROGS_DIR)/kld_usbserial.elf) \
                $(wildcard $(USERPROGS_DIR)/kld_hwsim.elf)
ifeq ($(KURONO_KLD_EMBED),1)
ifneq ($(strip $(KLD_EMBED_ELF)),)
ifeq ($(wildcard $(KLD_MATCH_SRC)),)
$(error KURONO_KLD_EMBED=1 with a KLD driver container but no kld/build/kld_match_table.cpp; run "make -C kld driver=<family>" first, its all target generates the table)
endif
endif
endif
ifneq ($(wildcard $(KLD_MATCH_SRC)),)
MEDIA_OBJS += $(KLD_MATCH_OBJ) $(BUILD)/kernel/kld_table_mark.o
else ifneq ($(filter iso pack gpu-efi,$(MAKECMDGOALS)),)
# without the table no wi-fi, touchpad or gpu driver ever starts, and nothing says so.
ifneq ($(KURONO_NO_KLD),1)
$(error no kld/build/kld_match_table.cpp: this image would start no KLD driver. run "make -C kld driver=<family>" first, or KURONO_NO_KLD=1 to build without drivers)
endif
else ifneq ($(KURONO_NO_KLD),1)
# every other goal says it too: a kernel built inside kurono came out without drivers
$(warning no kld/build/kld_match_table.cpp: this kernel will start no KLD driver (wi-fi, touchpad, gpu). `kwork build` takes the table of the running system)
endif
$(KLD_MATCH_OBJ): $(KLD_MATCH_SRC)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -I$(SRC)/kernel -c $< -o $@

# Object files
ASM_OBJS = $(patsubst $(SRC)/%.asm, $(BUILD)/%.o, $(ASM_SRCS))
CXX_OBJS = $(patsubst $(SRC)/%.cpp, $(BUILD)/%.o, $(CXX_SRCS))

# vendored lwext4: C99, freestanding, with the port's minimal libc headers.
# journal replay is the only use (see lwext4_port.h), so debug output and the
# host blockdev backends are compiled out.
LWEXT4_C_SRCS = $(wildcard $(LWEXT4_DIR)/src/*.c)
LWEXT4_OBJS   = $(patsubst $(LWEXT4_DIR)/src/%.c, $(BUILD)/third_party/lwext4/%.o, $(LWEXT4_C_SRCS))
LWEXT4_CFLAGS = -std=c99 -ffreestanding -O2 -fno-stack-protector \
                -mno-red-zone -m64 -mcmodel=large -fno-pie \
                -DCONFIG_USE_DEFAULT_CFG=1 -DCONFIG_USE_USER_MALLOC=1 \
                -DCONFIG_HAVE_OWN_ERRNO=1 -DCONFIG_HAVE_OWN_ASSERT=1 \
                -DCONFIG_DEBUG_PRINTF=0 -DCONFIG_DEBUG_ASSERT=0 \
                -DCONFIG_BLOCK_DEV_CACHE_SIZE=16 \
                -I$(LWEXT4_PORT_DIR)/include -I$(LWEXT4_DIR)/include \
                -include $(LWEXT4_PORT_DIR)/include/lwext4_user.h

ALL_OBJS = $(ASM_OBJS) $(CXX_OBJS) $(LWEXT4_OBJS)

# Output
KERNEL_BASE = $(BUILD)/kurono_base.elf
KERNEL   = $(BUILD)/kurono.elf
ISO      = $(BUILD)/kurono.iso
ISO_ALT  = ../iso/kurono.iso
EFI_APP  = $(BUILD)/boot/kurono_efi.efi
EFI_APP_EMERGENCY = $(BUILD)/boot/kurono_emergency.efi
EFI_APP_GPU = $(BUILD)/boot/kurono_efi_gpu.efi
EFI_APP_SETUP = $(BUILD)/boot/kurono_setup.efi
# file-mode loaders read the kernel from a file through the EFI Simple File System, so each kernel is
# stored once. On the ISO the file is \\boot\\kurono_base.elf on the FAT ESP. The loaders the
# installer writes to the new disk read \\KURONO.ELF from the KURONO volume.
KURONO_ISO_FILE_KERNELS ?= 1
EFI_APP_FILE                = $(BUILD)/boot/kurono_efi_file.efi
EFI_APP_EMERGENCY_FILE      = $(BUILD)/boot/kurono_emergency_file.efi
EFI_APP_SETUP_FILE          = $(BUILD)/boot/kurono_setup_file.efi
# the installed system's loaders: same source, kernel at \KURONO.ELF on the
# volume they are started from.
EFI_APP_INST_FILE           = $(BUILD)/boot/kurono_inst_file.efi
EFI_APP_INST_EMERGENCY_FILE = $(BUILD)/boot/kurono_inst_emergency_file.efi
GRUB_STANDALONE        = $(BUILD)/boot/grubx64.efi
ISO_ESP                = $(BUILD)/boot/iso_esp.img
ISO_FILE_DIR           = $(BUILD)/isodir_file

# media copies of the kernels have no DWARF debug sections. Every kernel ELF carries about 26 MB of
# .debug_* sections, but the EFI loaders and GRUB only read PT_LOAD, and the kernels never read their
# own section headers. The copies on the ISO ESP and the USB stick, and the copy the installer embeds
# and writes as \\KURONO.ELF, are stripped.
KURONO_KERNEL_DEBUG_SECTIONS ?= 0
KERNEL_BASE_MEDIA = $(BUILD)/boot/kurono_base_media.elf
KERNEL_MEDIA      = $(BUILD)/boot/kurono_media.elf
# --strip-debug removes only .debug_* (keeps .symtab/.strtab, so addr2line -f
# still names the function); a bare strip would drop the symbols too, so the
# "keep debug" mode must copy rather than strip.
ifeq ($(KURONO_KERNEL_DEBUG_SECTIONS),0)
KERNEL_MEDIA_CMD = $(STRIP) --strip-debug -o $@ $<
else
KERNEL_MEDIA_CMD = cp $< $@
endif
$(KERNEL_BASE_MEDIA): $(KERNEL_BASE)
	@mkdir -p $(dir $@)
	$(KERNEL_MEDIA_CMD)
$(KERNEL_MEDIA): $(KERNEL)
	@mkdir -p $(dir $@)
	$(KERNEL_MEDIA_CMD)

ifeq ($(KURONO_ISO_FILE_KERNELS),0)
INSTALLER_PAYLOAD_OBJS = $(BUILD)/boot/install_kernel_embed.o \
	$(BUILD)/boot/install_efi_embed.o \
	$(BUILD)/boot/install_efi_emergency_embed.o
else
# the base kernel is not embedded. The setup loader reads it and hands it to the installer
# kernel as an MB2 module (KURONO_EFI_MODULE_FILE below), so the installer kernel links about
# 46 MB less and the ISO carries the base kernel once. A build with the flag at 0 still
# embeds it.
INSTALLER_PAYLOAD_OBJS = $(BUILD)/boot/install_efi_inst_embed.o \
	$(BUILD)/boot/install_efi_inst_emergency_embed.o
endif

KURONO_BOOT_PROFILE ?= normal
KURONO_GRUB_TIMEOUT ?= 10
KURONO_CLI_RUN ?=
KURONO_CLI_POWEROFF ?= 0
KURONO_GUI_RUN ?=
# extra tokens appended to the main (Multiboot2 desktop) grub cmdline. used for
# headless self-test gates, e.g. KURONO_EXTRA_CMDLINE='kurono.kdf.test kurono.kdf.poweroff=1'.
#
KURONO_EXTRA_CMDLINE ?=
# firefox on the KLS needs AP thread scheduling. The scheduler is cooperative, with no preemption on
# the bsp, so without it every firefox worker thread (webrender compositor, rayon, ipc) timeshares
# cpu0. A thread that spins in userspace before parking (rust parking_lot) then starves the rest, the
# chrome main thread wedges during startup and the window never paints.
KURONO_FF_APTHREADS := $(if $(findstring firefox,$(KURONO_GUI_RUN)),kurono.apthreads=1,)
# autologin skips the lockscreen and boots straight to the desktop. It is on by default so
# that `make iso` and start.ps1 give an image that boots to the desktop, because the
# lockscreen's blocking Show() loop stalls headless and vm boots. Set KURONO_AUTOLOGIN=0
# for a real lockscreen build.
KURONO_AUTOLOGIN ?= 1

# bios menu indices. the "Kurono Setup" entry sits at index 3 (right after the
# main Multiboot2/desktop entry at 2), so the cli/emergency entries shift down by
# one vs. the old layout.
ifeq ($(KURONO_BOOT_PROFILE),cli)
KURONO_BIOS_DEFAULT = 6
else ifeq ($(KURONO_BOOT_PROFILE),emergency)
KURONO_BIOS_DEFAULT = 5
else
KURONO_BIOS_DEFAULT = 2
endif

KURONO_CLI_CMDLINE = -cli kurono_mode=cli kurono.text=1
ifneq ($(strip $(KURONO_CLI_RUN)),)
KURONO_CLI_CMDLINE += kurono.cli.run="$(KURONO_CLI_RUN)"
endif
ifeq ($(KURONO_CLI_POWEROFF),1)
KURONO_CLI_CMDLINE += kurono.cli.poweroff=1
endif

#  Targets
.PHONY: all iso run debug clean dirs efi gpu-efi debian-rootfs FORCE

all: dirs $(KERNEL)
	@echo "  Kurono OS kernel built: $(KERNEL)"

# Link

# ap trampoline object - must be defined before the link rules use it (make
# expands prerequisites at parse time).
AP_TRAMP_OBJ = $(BUILD)/boot/ap_trampoline.o
HYPER_OBJ = $(BUILD)/hyper/hyper_embed.o $(BUILD)/hotswap/keeper_embed.o

# KURONO_KERNEL_BASE only sets the top of the window for fixed-address programs, and only
# when it is above the 0x1C000000 of kurono_linker.ld. The kernel itself links in the high
# half. The base has to stay clear of the claude code binary, a fixed-address ET_EXEC at
# 0x200000..0x12e1d000. Unset means the classic 0x100000.
KBASE_LDFLAG = $(if $(KURONO_KERNEL_BASE),-Wl$(comma)--defsym$(comma)KERNEL_BASE=$(KURONO_KERNEL_BASE),)
comma := ,
$(KERNEL_BASE): $(ALL_OBJS) $(ALPINE_OBJS) $(DEBIAN_OBJS) $(MEDIA_OBJS) $(USERPROG_OBJS) $(AP_TRAMP_OBJ) $(HYPER_OBJ)
	$(CXX) $(CXXFLAGS) -no-pie -T $(SRC)/boot/kurono_linker.ld $(KBASE_LDFLAG) -nostdlib -o $@ $^ -lgcc

# KURONO_ISO_FILE_KERNELS switches INSTALLER_PAYLOAD_OBJS between the ~92 KB file-mode loaders and the
# ~95 MB embedded pair. Make compares timestamps, so flipping the flag between two builds would
# silently keep an up-to-date kurono.elf from the other mode. This stamp holds the mode that the
# current kurono.elf was linked with.
PAYLOAD_MODE_STAMP = $(BUILD)/boot/.payload_mode
KERNEL_OBJS = $(ALL_OBJS) $(ALPINE_OBJS) $(DEBIAN_OBJS) $(MEDIA_OBJS) $(USERPROG_OBJS) $(AP_TRAMP_OBJ) $(HYPER_OBJ) $(INSTALLER_PAYLOAD_OBJS) $(KPACK_FULL_OBJS) $(SETUP_KVID_OBJS) $(WIFI_FW_LINK_OBJ)

$(PAYLOAD_MODE_STAMP): FORCE
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(KURONO_ISO_FILE_KERNELS)' | cmp -s - $@ || printf '%s\n' '$(KURONO_ISO_FILE_KERNELS)' > $@

$(KERNEL): $(KERNEL_OBJS) $(PAYLOAD_MODE_STAMP)
	$(CXX) $(CXXFLAGS) -no-pie -T $(SRC)/boot/kurono_linker.ld $(KBASE_LDFLAG) -nostdlib -o $@ $(KERNEL_OBJS) -lgcc

# a setup clip as .rodata; the symbols are _binary_setup_gWxH_kvd_start/_end
$(BUILD)/setup/%.o: $(SETUP_KVID_DIR)/%.kvd
	@mkdir -p $(dir $@)
	cd $(SETUP_KVID_DIR) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  --add-section .note.GNU-stack=/dev/null \
	  --set-section-flags .note.GNU-stack=noload,readonly \
	  $(notdir $<) $(abspath $@)

# the facts are .incbin'd: make does not see them otherwise
$(BUILD)/system/setup_screen.o: $(SRC)/system/setup_facts.txt

# AP trampoline: flat 16/32/64-bit blob (nasm -f bin) embedded via objcopy
# runs at physical 0x8000 after SIPI; copied there at runtime by SMP::StartAPs.
$(BUILD)/boot/ap_trampoline.bin: $(SRC)/boot/ap_trampoline.asm
	@mkdir -p $(dir $@)
	$(NASM) -f bin $< -o $@
# the hypervisor: a program of its own, linked at its own address and carried as
# data, so it cannot call into kurono (src/hyper/DESIGN.md).
HYPER_CXXFLAGS = $(HYPER_TEST) -std=c++17 -ffreestanding -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti -fno-stack-protector \
                 -fno-threadsafe-statics -mno-red-zone -mgeneral-regs-only -mcmodel=kernel -fno-pie -fcf-protection=none \
                 -fno-builtin -fno-tree-loop-distribute-patterns -fno-asynchronous-unwind-tables -g -DKCRYPTO_HOSTTEST
HYPER_SRCS = $(SRC)/hyper/hv_main.cpp $(SRC)/hyper/hv_exit.cpp $(SRC)/hyper/hv_dead.cpp $(SRC)/hyper/hv_back.cpp $(SRC)/hyper/hv_dma.cpp $(SRC)/hyper/hv_guest.cpp $(SRC)/hyper/ept.cpp \
             $(SRC)/hyper/hv_screen.cpp $(SRC)/faultscreen/player.cpp $(SRC)/faultscreen/pic.cpp \
             $(SRC)/hyper/hv_keys.cpp $(SRC)/hyper/hv_record.cpp $(SRC)/hyper/hv_ask.cpp $(SRC)/hyper/hv_draw.cpp \
             $(SRC)/hyper/tile_ask.cpp $(SRC)/hyper/tile_word.cpp $(SRC)/hyper/tile_rescue.cpp $(SRC)/hyper/tile_spares.cpp $(SRC)/security/kcrypto.cpp
$(BUILD)/hyper/hyper.bin: $(HYPER_SRCS) $(SRC)/hyper/hv_water.cpp $(SRC)/hyper/hv_look.cpp $(SRC)/hyper/hv_asm.asm $(SRC)/hyper/hv.ld $(wildcard $(SRC)/hyper/*.h $(SRC)/faultscreen/*.h $(SRC)/security/kcrypto.h $(SRC)/system/key_layouts*.inc)
	@mkdir -p $(dir $@)
	$(NASM) -f elf64 $(SRC)/hyper/hv_asm.asm -o $(BUILD)/hyper/hv_asm.o
	for f in $(HYPER_SRCS); do $(CXX) $(HYPER_CXXFLAGS) -c $$f -o $(BUILD)/hyper/$$(basename $$f .cpp).o || exit 1; done
	for f in water look; do $(CXX) $(filter-out -mgeneral-regs-only,$(HYPER_CXXFLAGS)) -msse2 -mno-avx -O3 -ffast-math -c $(SRC)/hyper/hv_$$f.cpp -o $(BUILD)/hyper/hv_$$f.o || exit 1; done
	$(LD) -T $(SRC)/hyper/hv.ld -nostdlib -z noexecstack --no-warn-rwx-segments -o $(BUILD)/hyper/hyper.elf \
	  $(BUILD)/hyper/hv_asm.o $(addprefix $(BUILD)/hyper/,$(notdir $(HYPER_SRCS:.cpp=.o))) $(BUILD)/hyper/hv_water.o $(BUILD)/hyper/hv_look.o
	$(OBJCOPY) -O binary $(BUILD)/hyper/hyper.elf $@
$(BUILD)/hyper/hyper_embed.o: $(BUILD)/hyper/hyper.bin
	cd $(BUILD)/hyper && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 --rename-section .data=.rodata,alloc,load,readonly,data,contents hyper.bin hyper_embed.o
# the keeper of a kernel hot swap: a program of its own too, position independent
KEEPER_CXXFLAGS = -std=c++17 -ffreestanding -O2 -Wall -Wextra -Werror -fno-exceptions -fno-rtti -fno-stack-protector \
                  -fno-threadsafe-statics -mno-red-zone -mgeneral-regs-only -mcmodel=small -fpie -fvisibility=hidden -fcf-protection=none \
                  -fno-jump-tables -fno-builtin -fno-tree-loop-distribute-patterns -fno-asynchronous-unwind-tables -g
$(BUILD)/hotswap/keeper.bin: $(SRC)/hotswap/keeper.cpp $(SRC)/hotswap/keeper_asm.asm $(SRC)/hotswap/keeper.ld $(SRC)/hotswap/hot.h
	@mkdir -p $(dir $@)
	$(NASM) -f elf64 $(SRC)/hotswap/keeper_asm.asm -o $(BUILD)/hotswap/keeper_asm.o
	$(CXX) $(KEEPER_CXXFLAGS) -c $(SRC)/hotswap/keeper.cpp -o $(BUILD)/hotswap/keeper.o
	$(LD) -T $(SRC)/hotswap/keeper.ld -nostdlib -z noexecstack --no-warn-rwx-segments -o $(BUILD)/hotswap/keeper.elf $(BUILD)/hotswap/keeper_asm.o $(BUILD)/hotswap/keeper.o
	$(OBJCOPY) -O binary $(BUILD)/hotswap/keeper.elf $@
$(BUILD)/hotswap/keeper_embed.o: $(BUILD)/hotswap/keeper.bin
	cd $(BUILD)/hotswap && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 --rename-section .data=.rodata,alloc,load,readonly,data,contents keeper.bin keeper_embed.o
$(BUILD)/hyper/load.o $(BUILD)/hyper/selftest.o: $(wildcard $(SRC)/hyper/load.h $(SRC)/hyper/hyper.h)

$(AP_TRAMP_OBJ): $(BUILD)/boot/ap_trampoline.bin
	cd $(BUILD)/boot && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  ap_trampoline.bin ap_trampoline.o

$(ALPINE_KERNEL_OBJ): $(ALPINE_KERNEL_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/vmlinuz-virt && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  vmlinuz-virt alpine_kernel.o && \
	rm -f vmlinuz-virt

$(ALPINE_INITRD_OBJ): $(ALPINE_INITRD_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/initramfs-virt && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  initramfs-virt alpine_initramfs.o && \
	rm -f initramfs-virt

$(XKB_TAR_OBJ): $(XKB_TAR_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/kurono_xkb && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kurono_xkb kurono_xkb.o && \
	rm -f kurono_xkb

# the emoji packs
ifeq ($(EMOJI_OK),1)
$(EMOJI_PAK): $(SRC)/../tools/emoji/mk_fontpack.py $(EMOJI_TTF_SRC)
	@mkdir -p $(BUILD)/emoji
	python3 $(SRC)/../tools/emoji/mk_fontpack.py $(BUILD)/emoji
$(FALLBK_PAK): $(EMOJI_PAK)
$(NOTOEMJ_TTF): $(EMOJI_TTF_SRC)
	@mkdir -p $(BUILD)/emoji
	cp $< $@
# objcopy names the symbols after the file it reads, so each pack is copied to that name first
define emoji_obj
$(BUILD)/$(1).o: $(2)
	cp $$< $(BUILD)/emoji/$(1) && cd $(BUILD)/emoji && $$(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents $(1) ../$(1).o
endef
$(eval $(call emoji_obj,kurono_emojipak,$(EMOJI_PAK)))
$(eval $(call emoji_obj,kurono_fallbkpak,$(FALLBK_PAK)))
$(eval $(call emoji_obj,kurono_notoemoji,$(NOTOEMJ_TTF)))
endif

$(FONTS_TAR_OBJ): $(FONTS_TAR_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/kurono_fonts && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kurono_fonts kurono_fonts.o && \
	rm -f kurono_fonts

$(NSSLIBS_TAR_OBJ): $(NSSLIBS_TAR_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/kurono_nsslibs && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kurono_nsslibs kurono_nsslibs.o && \
	rm -f kurono_nsslibs

$(ICU_DAT_OBJ): $(ICU_DAT_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/kurono_icudt && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kurono_icudt kurono_icudt.o && \
	rm -f kurono_icudt

$(PRINTRT_OBJ): $(PRINTRT_TAR)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/printrt_tar && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  printrt_tar printrt_tar.o && \
	rm -f printrt_tar

$(BUILD)/fault_%.o: $(FAULT_PIC_DIR)/F%.PIC
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/fault_$* && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  fault_$* fault_$*.o && \
	rm -f fault_$*

# DRVSET.TAR: the kld driver containers the setup kernel carries
$(DRVSET_STAMP): FORCE
	@mkdir -p $(dir $@)
	@inlist=''; allfams=''; missing=''; reqfail=''; \
	for pair in $(DRVSET_PAIRS); do \
	  fam=$${pair%%:*}; dst=$${pair##*:}; \
	  src=$(abspath $(SRC)/../kld/build)/$$fam/kld-$$fam.elf; \
	  allfams="$$allfams $$fam"; \
	  if [ -f "$$src" ]; then \
	    inlist="$$inlist $$src"; \
	    echo "  drvset: in $$fam ($$dst)"; \
	  else \
	    missing="$$missing $$fam"; \
	    echo "  drvset: missing $$fam ($$dst)"; \
	  fi; \
	done; \
	for r in $(KURONO_REQUIRE_DRIVERS); do \
	  case " $$allfams " in *" $$r "*) ;; *) echo "drvset: required driver '$$r' is not a driver-set family" >&2; reqfail=1; continue;; esac; \
	  case " $$missing " in *" $$r "*) echo "drvset: required driver '$$r' is missing (build its container first)" >&2; reqfail=1;; esac; \
	done; \
	[ -z "$$reqfail" ] || exit 1; \
	if [ ! -f $@ ] || ! printf '%s\n' "$$inlist" | cmp -s - $@; then printf '%s\n' "$$inlist" > $@; fi

$(DRVSET_TAR): $(DRVSET_STAMP) $(DRVSET_SRCS)
	@mkdir -p $(BUILD)
	@rm -rf $(BUILD)/drvset.tmp; mkdir -p $(BUILD)/drvset.tmp
	@: > $(BUILD)/drvset.files
	@for pair in $(DRVSET_PAIRS); do \
	  fam=$${pair%%:*}; dst=$${pair##*:}; \
	  src=$(abspath $(SRC)/../kld/build)/$$fam/kld-$$fam.elf; \
	  if [ -f "$$src" ]; then \
	    objcopy --strip-debug "$$src" "$(BUILD)/drvset.tmp/$$dst" || { echo "  drvset: FAILED container $$dst"; exit 1; }; \
	    printf '%s\n' "$$dst" >> $(BUILD)/drvset.files; \
	  fi; \
	done
	@tar --format=ustar --owner=0 --group=0 --numeric-owner --mtime='UTC 2026-01-01' \
	  -cf $@.tmp -C $(BUILD)/drvset.tmp -T $(BUILD)/drvset.files
	@mv -f $@.tmp $@
	@rm -rf $(BUILD)/drvset.tmp $(BUILD)/drvset.files
	@echo "  DRVSET.TAR: $$(stat -c %s $@) bytes"

$(DRVSET_OBJ): $(DRVSET_TAR)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/drvset_tar && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  --add-section .note.GNU-stack=/dev/null \
	  --set-section-flags .note.GNU-stack=noload,readonly \
	  drvset_tar drvset_tar.o && \
	rm -f drvset_tar

$(PIXBUF_OBJ): $(PIXBUF_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/kurono_pixbuf && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kurono_pixbuf kurono_pixbuf.o && \
	rm -f kurono_pixbuf

$(INTER_REG_OBJ): $(INTER_REG_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/inter_regular_otf && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  inter_regular_otf inter_regular.o && \
	rm -f inter_regular_otf

$(INTER_SEMI_OBJ): $(INTER_SEMI_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/inter_semibold_otf && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  inter_semibold_otf inter_semibold.o && \
	rm -f inter_semibold_otf

# Embed the Red Hat Display faces (lock screen) via objcopy
$(BUILD)/rhd_%.o: $(SRC)/assets/fonts/RedHatDisplay-%.otf
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/rhd_$*_otf && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  rhd_$*_otf rhd_$*.o && \
	rm -f rhd_$*_otf

$(MONO_OBJ): $(MONO_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/dejavu_mono_ttf && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  dejavu_mono_ttf dejavu_mono.o && \
	rm -f dejavu_mono_ttf

$(ICONS_OBJ): $(ICONS_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/modern_icons_bin && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  modern_icons_bin modern_icons.o && \
	rm -f modern_icons_bin

$(KEYMAPS_OBJ): $(KEYMAPS_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/keymaps_bin && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  keymaps_bin keymaps.o && \
	rm -f keymaps_bin

$(TZDB_OBJ): $(TZDB_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/tzdb_bin && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  tzdb_bin tzdb.o && \
	rm -f tzdb_bin

$(DEBIAN_ROOTFS_OBJ): $(DEBIAN_ROOTFS_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/debian-minbase.ext4 && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  debian-minbase.ext4 debian_rootfs.o && \
	rm -f debian-minbase.ext4

$(DENJI_MP4_OBJ): $(DENJI_MP4_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/denji.mp4 && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  --add-section .note.GNU-stack=/dev/null \
	  --set-section-flags .note.GNU-stack=noload,readonly \
	  denji.mp4 denji_mp4.o && \
	rm -f denji.mp4

$(DENJI_KVID_OBJ): $(DENJI_KVID_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/denji.kvid && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  --add-section .note.GNU-stack=/dev/null \
	  --set-section-flags .note.GNU-stack=noload,readonly \
	  denji.kvid denji_kvid.o && \
	rm -f denji.kvid

# Embed user-imported ssstik.mp4 + ssstik.kvid via objcopy
$(SSSTIK_MP4_OBJ): $(SSSTIK_MP4_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/ssstik.mp4 && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  --add-section .note.GNU-stack=/dev/null \
	  --set-section-flags .note.GNU-stack=noload,readonly \
	  ssstik.mp4 ssstik_mp4.o && \
	rm -f ssstik.mp4

$(SSSTIK_KVID_OBJ): $(SSSTIK_KVID_BIN)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/ssstik.kvid && \
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  --add-section .note.GNU-stack=/dev/null \
	  --set-section-flags .note.GNU-stack=noload,readonly \
	  ssstik.kvid ssstik_kvid.o && \
	rm -f ssstik.kvid

$(BUILD)/%.o: $(SRC)/%.asm
	@mkdir -p $(dir $@)
	$(NASM) $(ASFLAGS) $< -o $@
$(BUILD)/userprogs/%.elf: $(USERPROGS_DIR)/%.asm $(USERPROGS_DIR)/user.ld
	@mkdir -p $(dir $@)
	$(NASM) -f elf64 $< -o $(BUILD)/userprogs/$*.o
	$(LD) -nostdlib -static -T $(USERPROGS_DIR)/user.ld -o $@ $(BUILD)/userprogs/$*.o

$(HELLO_USER_OBJ): $(HELLO_USER_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/hello.elf.bin
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  hello.elf.bin hello_user_embed.o
	rm -f $(BUILD)/userprogs/hello.elf.bin

$(HELLO_X64_OBJ): $(HELLO_X64_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/hello_x64.elf.bin
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  hello_x64.elf.bin hello_x64_user_embed.o
	rm -f $(BUILD)/userprogs/hello_x64.elf.bin

# embed the prebuilt musl-static hello blob
$(HELLO_MUSL_OBJ): $(HELLO_MUSL_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/hello_musl.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  hello_musl.elf hello_musl_user_embed.o
	rm -f $(BUILD)/userprogs/hello_musl.elf

# embed the prebuilt musl-static ffmpeg blob
$(FFMPEG_OBJ): $(FFMPEG_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/ffmpeg.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  ffmpeg.elf ffmpeg_user_embed.o
	rm -f $(BUILD)/userprogs/ffmpeg.elf

# embed the wl_shm wayland test client blob
$(WLSHM_OBJ): $(WLSHM_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/wl_shm_test.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  wl_shm_test.elf wl_shm_test_user_embed.o
	rm -f $(BUILD)/userprogs/wl_shm_test.elf

# embed the pthreads smoke-test blob
$(PTHREAD_OBJ): $(PTHREAD_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/pthread_test.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  pthread_test.elf pthread_test_user_embed.o
	rm -f $(BUILD)/userprogs/pthread_test.elf

# compile + embed the L2 mmap hole reuse test (static musl, pthreads).
$(MMAPREUSE_ELF): $(MMAPREUSE_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -pthread -o $@ $<
$(MMAPREUSE_OBJ): $(MMAPREUSE_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  mmap_reuse_test.elf mmap_reuse_test_user_embed.o

# the ring-3 calculator, /system/apps/calculator (kurono.r3apps=calculator).
$(KUI_CALC_ELF): $(SRC)/apps/calculator.cpp $(SRC)/apps/calculator.h $(KUI_R3_DEPS)
	@mkdir -p $(dir $@)
	$(KUI_R3_CXX) $(KUI_R3_FLAGS) -static -no-pie -o $@ $(SRC)/apps/calculator.cpp $(KUI_R3_LIB)
	strip $@
$(KUI_CALC_OBJ): $(KUI_CALC_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kui_calculator.elf kui_calculator_user_embed.o

# the ring-3 clock, /system/apps/clock (kurono.r3apps=clock).
$(KUI_CLOCK_ELF): $(SRC)/apps/clock.cpp $(SRC)/apps/clock.h $(SRC)/apps/clock_api.h $(KUI_R3_DEPS)
	@mkdir -p $(dir $@)
	$(KUI_R3_CXX) $(KUI_R3_FLAGS) -static -no-pie -o $@ $(SRC)/apps/clock.cpp $(KUI_R3_LIB)
	strip $@
$(KUI_CLOCK_OBJ): $(KUI_CLOCK_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kui_clock.elf kui_clock_user_embed.o

# the ring-3 text editor, Files and Task Manager, /system/apps/<name>.
$(BUILD)/apps/text_editor.o: $(wildcard $(SRC)/apps/editor/*.h) $(wildcard $(SRC)/apps/editor/*.inc)
$(KUI_EDITOR_ELF): $(SRC)/apps/text_editor.cpp $(SRC)/apps/text_editor.h $(wildcard $(SRC)/apps/editor/*.h) $(wildcard $(SRC)/apps/editor/*.inc) $(KUI_R3_DEPS)
	@mkdir -p $(dir $@)
	$(KUI_R3_CXX) $(KUI_R3_FLAGS) -static -no-pie -o $@ $(SRC)/apps/text_editor.cpp $(KUI_R3_LIB)
	strip $@
$(KUI_EDITOR_OBJ): $(KUI_EDITOR_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kui_texteditor.elf kui_texteditor_user_embed.o
$(KUI_FILES_ELF): $(SRC)/apps/file_manager.cpp $(SRC)/apps/file_manager.h $(KUI_R3_DEPS)
	@mkdir -p $(dir $@)
	$(KUI_R3_CXX) $(KUI_R3_FLAGS) -static -no-pie -o $@ $(SRC)/apps/file_manager.cpp $(KUI_R3_LIB)
	strip $@
$(KUI_FILES_OBJ): $(KUI_FILES_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kui_files.elf kui_files_user_embed.o
$(KUI_TASKMGR_ELF): $(SRC)/apps/task_manager.cpp $(SRC)/apps/task_manager.h $(KUI_R3_DEPS)
	@mkdir -p $(dir $@)
	$(KUI_R3_CXX) $(KUI_R3_FLAGS) -static -no-pie -o $@ $(SRC)/apps/task_manager.cpp $(KUI_R3_LIB)
	strip $@
$(KUI_TASKMGR_OBJ): $(KUI_TASKMGR_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kui_taskmgr.elf kui_taskmgr_user_embed.o
$(KUI_MEDIA_ELF): $(KUI_R3_MEDIA_SRC) $(SRC)/apps/media_player.h $(SRC)/apps/media_audio.h $(SRC)/apps/media_video.h $(KUI_R3_DEPS)
	@mkdir -p $(dir $@)
	$(KUI_R3_CXX) $(KUI_R3_FLAGS) -static -no-pie -o $@ $(KUI_R3_MEDIA_SRC) $(KUI_R3_LIB)
	strip $@
$(KUI_MEDIA_OBJ): $(KUI_MEDIA_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kui_mediaplayer.elf kui_mediaplayer_user_embed.o
$(KUI_DENJI_ELF): $(KUI_R3_DENJI_SRC) $(SRC)/apps/denji_app.h $(SRC)/apps/media_text.h $(SRC)/media/video_player.h $(KUI_R3_DEPS)
	@mkdir -p $(dir $@)
	$(KUI_R3_CXX) $(KUI_R3_FLAGS) -static -no-pie -o $@ $(KUI_R3_DENJI_SRC) $(KUI_R3_LIB)
	strip $@
$(KUI_DENJI_OBJ): $(KUI_DENJI_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kui_denji.elf kui_denji_user_embed.o
# the ring-3 terminal: a plain pty emulator, /system/apps/terminal. the Vt emulator is the
# same source the in-kernel terminal uses.
$(KUI_TERM_ELF): $(SRC)/apps/terminal_r3.cpp $(SRC)/apps/vt.cpp $(SRC)/apps/vt.h $(SRC)/apps/term_select.h $(KUI_R3_DEPS)
	@mkdir -p $(dir $@)
	$(KUI_R3_CXX) $(KUI_R3_FLAGS) -static -no-pie -o $@ $(SRC)/apps/terminal_r3.cpp $(SRC)/apps/vt.cpp $(KUI_R3_LIB)
	strip $@
$(KUI_TERM_OBJ): $(KUI_TERM_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kui_terminal.elf kui_terminal_user_embed.o
# user pictures: png/jpeg through the checked decoder
KUI_R3_SETTINGS_IMG = $(SRC)/kui/kui_image.cpp $(SRC)/third_party/stb_image_glue.cpp
$(KUI_SETTINGS_ELF): $(KUI_R3_SETTINGS_SRC) $(KUI_R3_SETTINGS_IMG) $(SRC)/apps/system_settings.h $(SRC)/apps/settings_kit.h $(SRC)/kui/ring3/kui_r3_settings.cpp $(KUI_R3_DEPS) $(TZDB_OBJ)
	@mkdir -p $(dir $@)
	$(KUI_R3_CXX) $(KUI_R3_FLAGS) -static -no-pie -o $@ $(KUI_R3_SETTINGS_SRC) $(KUI_R3_SETTINGS_IMG) $(SRC)/kui/ring3/kui_r3_settings.cpp $(TZDB_OBJ) $(KUI_R3_LIB)
	strip $@
$(KUI_SETTINGS_OBJ): $(KUI_SETTINGS_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kui_settings.elf kui_settings_user_embed.o
$(KUI_INSTALLER_ELF): $(SRC)/apps/installer_app.cpp $(SRC)/apps/installer_app.h $(SRC)/system/installer_proto.h $(KUI_R3_DEPS)
	@mkdir -p $(dir $@)
	$(KUI_R3_CXX) $(KUI_R3_FLAGS) -static -no-pie -o $@ $(SRC)/apps/installer_app.cpp $(KUI_R3_LIB)
	strip $@
$(KUI_INSTALLER_OBJ): $(KUI_INSTALLER_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kui_installer.elf kui_installer_user_embed.o

# the camera app. musl has no linux/ headers, so the host ones come after its own
$(KUI_CAMERA_ELF): $(KUI_R3_CAMERA_SRC) $(SRC)/apps/camera_capture.h $(SRC)/apps/camera_media.h $(SRC)/media/kvid.h $(SRC)/third_party/stb_image.h $(KUI_R3_DEPS)
	@mkdir -p $(dir $@)
	$(KUI_R3_CXX) $(KUI_R3_FLAGS) -idirafter /usr/include -idirafter /usr/include/x86_64-linux-gnu -static -no-pie -o $@ $(KUI_R3_CAMERA_SRC) $(KUI_R3_LIB)
	strip $@
$(KUI_CAMERA_OBJ): $(KUI_CAMERA_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kui_camera.elf kui_camera_user_embed.o

# store toolkit test card: the kui library + stb_image (png/jpeg) + kui_image.cpp
$(KUI_STORETEST_ELF): $(SRC)/apps/kui_storetest.cpp $(SRC)/apps/kui_storetest_data.h $(SRC)/kui/kui_image.cpp $(SRC)/kui/kui_image.h $(SRC)/kui/kui_scroll.h $(SRC)/third_party/stb_image_glue.cpp $(SRC)/third_party/stb_image.h $(KUI_R3_DEPS)
	@mkdir -p $(dir $@)
	$(KUI_R3_CXX) $(KUI_R3_FLAGS) -static -no-pie -o $@ $(SRC)/apps/kui_storetest.cpp $(SRC)/kui/kui_image.cpp $(SRC)/third_party/stb_image_glue.cpp $(KUI_R3_LIB)
	strip $@
$(KUI_STORETEST_OBJ): $(KUI_STORETEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kui_storetest.elf kui_storetest_user_embed.o

# compile the signal-delivery self-test from source (musl-static, no-pie ET_EXEC)
# then embed it as a blob, same as the prebuilt userprogs
$(SIGNAL_ELF): $(SIGNAL_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(SIGNAL_OBJ): $(SIGNAL_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  signal_test.elf signal_test_user_embed.o

# compile + embed the interruptible-sleep self-test (musl-static, no-pie).
$(SLEEPTEST_ELF): $(SLEEPTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(SLEEPTEST_OBJ): $(SLEEPTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  sleeptest.elf sleeptest_user_embed.o
$(FDTEST_ELF): $(FDTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(FDTEST_OBJ): $(FDTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  fdtest.elf fdtest_user_embed.o

# compile + embed the parallel tree-walk test (kurono.findtest=1).
$(FINDTEST_ELF): $(FINDTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(FINDTEST_OBJ): $(FINDTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  findtest.elf findtest_user_embed.o

# compile and embed the userspace wake-latency probe (kurono.irqlat). It is the KLD
# go/no-go instrument, musl-static and no-pie, built the same way as signal_test. The
# prebuilt kld acpica container is embedded here too (kurono.kld.acpi=1).
$(BUILD)/userprogs/klkl_user_embed.o: $(KLKL_ELF)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 --rename-section .data=.rodata,alloc,load,readonly,data,contents klkl.elf klkl_user_embed.o

$(KLDACPI_OBJ): $(KLDACPI_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_acpi.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 --rename-section .data=.rodata,alloc,load,readonly,data,contents kld_acpi.elf kld_acpi_user_embed.o
	rm -f $(BUILD)/userprogs/kld_acpi.elf

$(KLDI2CHID_OBJ): $(KLDI2CHID_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_i2chid.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 --rename-section .data=.rodata,alloc,load,readonly,data,contents kld_i2chid.elf kld_i2chid_user_embed.o
	rm -f $(BUILD)/userprogs/kld_i2chid.elf

# compile + embed the kld network a/b instrument (kurono.kld.bench=1).
$(KLDBENCH_ELF): $(KLDBENCH_SRC) $(USERPROGS_DIR)/ds_tas.h
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $< -idirafter $(BEARSSL_DIR)/inc -idirafter /usr/include $(BEARSSL_DIR)/libbearssl.a
$(KLDBENCH_OBJ): $(KLDBENCH_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 --rename-section .data=.rodata,alloc,load,readonly,data,contents kldnetbench.elf kldnetbench_user_embed.o

$(IRQLAT_ELF): $(IRQLAT_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -pthread -o $@ $<
$(IRQLAT_OBJ): $(IRQLAT_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  irqlat.elf irqlat_user_embed.o

# compile + embed the parked-poll cost probe (kurono.pollrestart=N[,kind]).
$(POLLRESTART_ELF): $(POLLRESTART_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -pthread -o $@ $<
$(POLLRESTART_OBJ): $(POLLRESTART_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  pollrestart.elf pollrestart_user_embed.o

# compile + embed the per-syscall cost probe (kurono.sysbench=N).
$(SYSBENCH_ELF): $(SYSBENCH_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(SYSBENCH_OBJ): $(SYSBENCH_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  sysbench.elf sysbench_user_embed.o

# compile + embed the cpu scaling probe (kurono.smpscale=N).
$(SMPSCALE_ELF): $(SMPSCALE_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -pthread -o $@ $<
$(SMPSCALE_OBJ): $(SMPSCALE_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 --rename-section .data=.rodata,alloc,load,readonly,data,contents smpscale.elf smpscale_user_embed.o

# compile + embed the posix_spawn static-elf64 repro (kurono.spawntest=1).
$(SPAWNTEST_ELF): $(SPAWNTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(SPAWNTEST_OBJ): $(SPAWNTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  spawntest.elf spawntest_user_embed.o

# xdg-open for linux programs: asks the desktop (kui_launch) to open a file or link
$(XDGOPEN_ELF): $(USERPROGS_DIR)/xdgopen.c $(SRC)/kui/kui_launch_proto.h
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -Os -Wall -o $@ $<
$(XDGOPEN_OBJ): $(XDGOPEN_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  xdgopen.elf xdgopen_user_embed.o

# compile + embed the open-items checks (kurono.opentest=1).
$(OPENTEST_ELF): $(OPENTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -pthread -o $@ $<
$(OPENTEST_OBJ): $(OPENTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  opentest.elf opentest_user_embed.o

# compile + embed the process syscall checks (kurono.proctest=1).
$(PROCTEST_ELF): $(PROCTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -pthread -o $@ $<
$(PROCTEST_OBJ): $(PROCTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  proctest.elf proctest_user_embed.o

# compile + embed the freeze test busy load program.
$(FREEZEBUSY_ELF): $(FREEZEBUSY_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(FREEZEBUSY_OBJ): $(FREEZEBUSY_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  freezebusy.elf freezebusy_user_embed.o

# compile + embed the shared-mapping and inotify checks (kurono.shmtest=1).
$(SHMTEST_ELF): $(SHMTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(SHMTEST_OBJ): $(SHMTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  shmtest.elf shmtest_user_embed.o

# compile + embed the ipc and file checks (kurono.ipctest=1).
$(IPCTEST_ELF): $(IPCTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(IPCTEST_OBJ): $(IPCTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  ipctest.elf ipctest_user_embed.o

# compile + embed the pulse protocol fuzzer (kurono.pulsefuzz=1).
$(PULSEFUZZ_ELF): $(PULSEFUZZ_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(PULSEFUZZ_OBJ): $(PULSEFUZZ_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  pulsefuzz.elf pulsefuzz_user_embed.o

# compile + embed the dbus session bus fuzzer (kurono.dbusfuzz=1).
$(DBUSFUZZ_ELF): $(DBUSFUZZ_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(DBUSFUZZ_OBJ): $(DBUSFUZZ_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  dbusfuzz.elf dbusfuzz_user_embed.o

# compile + embed the wayland protocol fuzzer (kurono.wlfuzz=1).
$(WLFUZZ_ELF): $(WLFUZZ_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(WLFUZZ_OBJ): $(WLFUZZ_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  wlfuzz.elf wlfuzz_user_embed.o

# compile + embed the open-file and path limit checks (kurono.limtest=1).
$(LIMTEST_ELF): $(LIMTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(LIMTEST_OBJ): $(LIMTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  limtest.elf limtest_user_embed.o

# compile + embed the data volume standard test (kurono.dvtest=1).
$(DVTEST_ELF): $(DVTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -pthread -o $@ $<
$(DVTEST_OBJ): $(DVTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  dvtest.elf dvtest_user_embed.o

# compile + embed the loopback and server checks (kurono.lotest=1).
$(LOTEST_ELF): $(LOTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -pthread -o $@ $<
$(LOTEST_OBJ): $(LOTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  lotest.elf lotest_user_embed.o

# compile + embed the netlink and SIOCGIF checks (kurono.nltest=1).
$(NLTEST_ELF): $(NLTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(NLTEST_OBJ): $(NLTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  nltest.elf nltest_user_embed.o
$(MICTEST_ELF): $(MICTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(MICTEST_OBJ): $(MICTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  mictest.elf mictest_user_embed.o
$(KCASTTEST_ELF): $(KCASTTEST_SRC) $(SRC)/ui/kcast_proto.h
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -I$(SRC) -o $@ $<
$(KCASTTEST_OBJ): $(KCASTTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kcasttest.elf kcasttest_user_embed.o

# compile + embed the vector-state stress (kurono.fpustress=1).
$(FPUSTRESS_ELF): $(FPUSTRESS_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -pthread -o $@ $<
$(FPUSTRESS_OBJ): $(FPUSTRESS_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  fpustress.elf fpustress_user_embed.o

# compile + embed the statx checks (kurono.statxtest=1).
$(STATXTEST_ELF): $(STATXTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -pthread -o $@ $<
$(STATXTEST_OBJ): $(STATXTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  statxtest.elf statxtest_user_embed.o

# optional KLD firmware ustar (KURONO_KLD_FW=1).
$(KLD_FW_TAR): $(wildcard $(KLD_FW_DIR)/*)
	@mkdir -p $(dir $@)
	cd $(KLD_FW_DIR) && tar -cf $(abspath $(KLD_FW_TAR)) $(notdir $(wildcard $(KLD_FW_DIR)/*))
$(KLD_FW_OBJ): $(KLD_FW_TAR)
	@mkdir -p $(dir $@)
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kld_firmware.tar kurono_kld_fw.o

# the Wi-Fi firmware container the setup ISO carries. built from
# the fetched pinned set by tools/linuxget/build_wifi_fw.sh, which verifies
# every file against src/system/lg_fw_table.h before packing and compresses it
# with the kernel's own lz4 codec. src/system/wifi_fw.cpp unpacks it.
$(WIFI_FW_BIN): $(wildcard $(WIFI_FW_SRC_DIR)/*) $(abspath $(SRC)/../tools/linuxget/build_wifi_fw.sh) \
                $(abspath $(SRC)/../tools/linuxget/mkfwimg.cpp) $(abspath $(SRC)/../tools/linuxget/wifi_fw.py) \
                $(SRC)/system/lg_fw_table.h $(SRC)/kernel/kmemx_lz4.cpp
	@mkdir -p $(dir $@)
	bash $(abspath $(SRC)/../tools/linuxget/build_wifi_fw.sh) $(WIFI_FW_SRC_DIR) $(abspath $@) $(WIFI_FW_LIMIT_MB)
$(WIFI_FW_OBJ): $(WIFI_FW_BIN)
	@mkdir -p $(dir $@)
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  wifi_fw.bin wifi_fw_bin.o
$(STICK_FW_BIN): $(STICK_FW_SRC_DIR)/WHENCE $(SRC)/system/lg_fw_table.h \
                 $(abspath $(SRC)/../tools/linuxget/build_wifi_fw.sh) $(abspath $(SRC)/../tools/linuxget/mkfwimg.cpp) \
                 $(abspath $(SRC)/../tools/linuxget/wifi_fw.py) $(SRC)/kernel/kmemx_lz4.cpp
	@mkdir -p $(dir $@)
	bash $(abspath $(SRC)/../tools/linuxget/build_wifi_fw.sh) $(STICK_FW_SRC_DIR) $(abspath $@) $(STICK_FW_LIMIT_MB) $(STICK_FW_PROFILE)

# embed the KLD driver container (kurono.kld=1). built separately by kld/Makefile
# against the pinned linux tree; this only wraps the prebuilt binary.
$(KLDE1K_OBJ): $(KLDE1K_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_e1000e.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  kld_e1000e.elf kld_e1000e_user_embed.o
	rm -f $(BUILD)/userprogs/kld_e1000e.elf

# embed the rtl8139 nic container (kurono.kld=rtl8139 / auto take).
$(KLD8139_OBJ): $(KLD8139_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_rtl8139.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  kld_rtl8139.elf kld_rtl8139_user_embed.o
	rm -f $(BUILD)/userprogs/kld_rtl8139.elf

# embed the e1000 nic container (kurono.kld=e1000 / auto take).
$(KLD1000_OBJ): $(KLD1000_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_e1000.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  kld_e1000.elf kld_e1000_user_embed.o
	rm -f $(BUILD)/userprogs/kld_e1000.elf

# embed the igb nic container (kurono.kld=igb / auto take).
$(KLDIGB_OBJ): $(KLDIGB_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_igb.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  kld_igb.elf kld_igb_user_embed.o
	rm -f $(BUILD)/userprogs/kld_igb.elf

# embed the pcnet32 nic container (kurono.kldtest=pcnet32 / auto take).
#
$(KLDPCNT_OBJ): $(KLDPCNT_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_pcnet32.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  kld_pcnet32.elf kld_pcnet32_user_embed.o
	rm -f $(BUILD)/userprogs/kld_pcnet32.elf

# embed the ne2k-pci nic container (kurono.kldtest=ne2k_pci).
$(KLDNE2K_OBJ): $(KLDNE2K_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_ne2k_pci.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  kld_ne2k_pci.elf kld_ne2k_pci_user_embed.o
	rm -f $(BUILD)/userprogs/kld_ne2k_pci.elf

# embed the vmxnet3 nic container (kurono.kldtest=vmxnet3).
$(KLDVMX_OBJ): $(KLDVMX_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_vmxnet3.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  kld_vmxnet3.elf kld_vmxnet3_user_embed.o
	rm -f $(BUILD)/userprogs/kld_vmxnet3.elf

# embed the virtio-net nic container (kurono.kld=virtio_net / auto take).
$(KLDVIRT_OBJ): $(KLDVIRT_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_virtio_net.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  kld_virtio_net.elf kld_virtio_net_user_embed.o
	rm -f $(BUILD)/userprogs/kld_virtio_net.elf

# embed the virtio-blk container (kurono.kldtest=virtio_blk).
$(KLDVBLK_OBJ): $(KLDVBLK_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_virtio_blk.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  kld_virtio_blk.elf kld_virtio_blk_user_embed.o
	rm -f $(BUILD)/userprogs/kld_virtio_blk.elf

# embed the usb xhci host container (kurono.kldtest=usbxhci).
$(KLDUSB_OBJ): $(KLDUSB_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_usbxhci.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  kld_usbxhci.elf kld_usbxhci_user_embed.o
	rm -f $(BUILD)/userprogs/kld_usbxhci.elf

# embed the usb mass-storage container (kurono.kldtest=usb_storage).
# embed the ahci container (kurono.kldtest=ahci).
$(KLDAHCI_OBJ): $(KLDAHCI_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_ahci.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kld_ahci.elf kld_ahci_user_embed.o
	rm -f $(BUILD)/userprogs/kld_ahci.elf

# embed the usb-net container (kurono.kldtest=usbnet).
$(KLDUBNET_OBJ): $(KLDUBNET_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_usbnet.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kld_usbnet.elf kld_usbnet_user_embed.o
	rm -f $(BUILD)/userprogs/kld_usbnet.elf

$(KLDUSBS_OBJ): $(KLDUSBS_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_usb_storage.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  kld_usb_storage.elf kld_usb_storage_user_embed.o
	rm -f $(BUILD)/userprogs/kld_usb_storage.elf

# embed the shim self-test container (kurono.kld=apitest).
$(KLDAPITEST_OBJ): $(KLDAPITEST_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_apitest.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  kld_apitest.elf kld_apitest_user_embed.o
	rm -f $(BUILD)/userprogs/kld_apitest.elf

# embed the iwlwifi container (kurono.kld=iwlwifi).
$(KLDIWL_OBJ): $(KLDIWL_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_iwlwifi.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  kld_iwlwifi.elf kld_iwlwifi_user_embed.o
	rm -f $(BUILD)/userprogs/kld_iwlwifi.elf

# embed the intel hd-audio container (kurono.kldtest=sndhda).
$(KLDSNDHDA_OBJ): $(KLDSNDHDA_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_sndhda.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 	  --rename-section .data=.rodata,alloc,load,readonly,data,contents 	  kld_sndhda.elf kld_sndhda_user_embed.o
	rm -f $(BUILD)/userprogs/kld_sndhda.elf

# embed the usb audio class container (kurono.kldtest=sndusb).
$(KLDSNDUSB_OBJ): $(KLDSNDUSB_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_sndusb.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kld_sndusb.elf kld_sndusb_user_embed.o
	rm -f $(BUILD)/userprogs/kld_sndusb.elf

# embed the usb-serial container (kurono.kldtest=usbserial).
$(KLDUSBSER_OBJ): $(KLDUSBSER_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_usbserial.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kld_usbserial.elf kld_usbserial_user_embed.o
	rm -f $(BUILD)/userprogs/kld_usbserial.elf

# embed the simulated wifi radio container (kurono.kldtest=hwsim).
$(KLDHWSIM_OBJ): $(KLDHWSIM_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kld_hwsim.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kld_hwsim.elf kld_hwsim_user_embed.o
	rm -f $(BUILD)/userprogs/kld_hwsim.elf
$(KLDDCIRRUS_OBJ): $(KLDDCIRRUS_ELF)
	@mkdir -p $(BUILD)/userprogs
	cp $< $(BUILD)/userprogs/kld_drmcirrus.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kld_drmcirrus.elf kld_drmcirrus_user_embed.o
	rm -f $(BUILD)/userprogs/kld_drmcirrus.elf

$(KLDBOCHS_OBJ): $(KLDBOCHS_ELF)
	@mkdir -p $(BUILD)/userprogs
	cp $< $(BUILD)/userprogs/kld_bochs.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kld_bochs.elf kld_bochs_user_embed.o
	rm -f $(BUILD)/userprogs/kld_bochs.elf

$(KLDI915_OBJ): $(KLDI915_ELF)
	@mkdir -p $(BUILD)/userprogs
	cp $< $(BUILD)/userprogs/kld_i915.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kld_i915.elf kld_i915_user_embed.o
	rm -f $(BUILD)/userprogs/kld_i915.elf

# embed the virtio-gpu container (kurono.kldtest=virtio_gpu).
$(KLDVGPU_OBJ): $(KLDVGPU_ELF)
	@mkdir -p $(BUILD)/userprogs
	cp $< $(BUILD)/userprogs/kld_virtio_gpu.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kld_virtio_gpu.elf kld_virtio_gpu_user_embed.o
	rm -f $(BUILD)/userprogs/kld_virtio_gpu.elf

# ring-3 audio daemon (kurono.r3audio=1): pulse server + mixer, musl static.
# pulsetest.c is the selftest client (kurono.r3audiotest=1); it is linked into audiod as
# pulsetest_main because posix_spawn of a static elf64 is not supported by the kls execve.
$(AUDIOD_ELF): $(AUDIOD_SRC) $(PULSETEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -Dmain=pulsetest_main -c -o $(PULSETEST_LIB) $(PULSETEST_SRC)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $(AUDIOD_SRC) $(PULSETEST_LIB) -lm -pthread
$(AUDIOD_OBJ): $(AUDIOD_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  audiod.elf audiod_user_embed.o

# kcastd and kcastcli: static musl like the other ring-3 services
$(KCASTD_ELF): $(KCASTD_SRC) $(KCASTD_HDR)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -Os -Wall -o $@ $(KCASTD_SRC) \
	  -I$(USERPROGS_DIR)/kcastd -I$(SRC)
$(KCASTD_OBJ): $(KCASTD_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kcastd.elf kcastd_user_embed.o
$(KPW_OBJ): $(KPW_SO)
	@mkdir -p $(dir $@)
	cp $(KPW_SO) $(BUILD)/userprogs/kpw.so
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kpw.so kpw_so_embed.o
$(FFAVC_OBJ): $(FFAVC_SO)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/ffavc.so
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  ffavc.so ffavc_so_embed.o
$(FFAVU_OBJ): $(FFAVU_SO)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/ffavu.so
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  ffavu.so ffavu_so_embed.o
$(KCASTCLI_ELF): $(KCASTCLI_SRC) $(USERPROGS_DIR)/kcastd/dbus_client.h $(SRC)/ui/kcast_proto.h
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -Os -Wall -o $@ $(KCASTCLI_SRC) \
	  -I$(USERPROGS_DIR)/kcastd -I$(SRC)
$(KCASTCLI_OBJ): $(KCASTCLI_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kcastcli.elf kcastcli_user_embed.o

# print service: cups-compatible ipp server and ipp client, tls from bearssl
$(KPRINT_ELF): $(KPRINT_SRC) $(wildcard $(USERPROGS_DIR)/kprint/*.h $(USERPROGS_DIR)/kprint/*.inc)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -Os -Wall -Wno-format-truncation -Wno-unused-result -s -o $@ $(KPRINT_SRC) \
	  -I third_party -idirafter $(BEARSSL_DIR)/inc -idirafter /usr/include $(BEARSSL_DIR)/libbearssl.a -lm
$(KPRINT_OBJ): $(KPRINT_ELF)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kprintd.elf kprintd_user_embed.o

# live wallpaper daemon: stb_image with its sse2 paths on (ring 3), pthreads.
$(KVCP_ELF): $(KVCP_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -s -o $@ $(KVCP_SRC) -pthread
$(KVCP_OBJ): $(KVCP_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kvcpud.elf kvcpud_user_embed.o

$(KWPD_ELF): $(KWPD_SRC) $(SRC)/ui/livewp_proto.h $(SRC)/third_party/stb_image.h
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -I$(SRC) -o $@ $(KWPD_SRC) -lm -pthread
$(KWPD_OBJ): $(KWPD_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kwallpaperd.elf kwallpaperd_user_embed.o

# audio control tool for ring 3 (kaudio restart|stop|status -> /dev/kaudio)
$(KAUDIO_ELF): $(KAUDIO_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(KAUDIO_OBJ): $(KAUDIO_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kaudio.elf kaudio_user_embed.o

# compile + embed the user-pointer validation regression test (kurono.uatest=1).
# proves uaccess actually rejects a kernel pointer rather than dereferencing it.
$(UATEST_ELF): $(UATEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(UATEST_OBJ): $(UATEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  uatest.elf uatest_user_embed.o

# compile + embed the privilege-gate regression (kurono.kentest=1).
$(KENTEST_ELF): $(KENTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(KENTEST_OBJ): $(KENTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kentest.elf kentest_user_embed.o

$(BTKEYTEST_ELF): $(BTKEYTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(BTKEYTEST_OBJ): $(BTKEYTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  btkeytest.elf btkeytest_user_embed.o

# compile + embed the ring-3 memory fill test (kurono.memtest=1).
$(CHURN_ELF): $(CHURN_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $< -lpthread
$(CHURN_OBJ): $(CHURN_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  churn.elf churn_user_embed.o

$(ECHILDTEST_ELF): $(ECHILDTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $< -lpthread
$(ECHILDTEST_OBJ): $(ECHILDTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  echildtest.elf echildtest_user_embed.o

$(VFX_ELF): $(VFX_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $< -lpthread
$(VFX_OBJ): $(VFX_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  vforkexectest.elf vforkexectest_user_embed.o

$(EXT4TEST_ELF): $(EXT4TEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $< -lpthread
$(EXT4TEST_OBJ): $(EXT4TEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  ext4test.elf ext4test_user_embed.o

$(MMAPTEST_ELF): $(MMAPTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(MMAPTEST_OBJ): $(MMAPTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  mmaptest.elf mmaptest_user_embed.o
$(MEMTEST_ELF): $(MEMTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(MEMTEST_OBJ): $(MEMTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  memtest.elf memtest_user_embed.o

$(KMEMALLOC_ELF): $(KMEMALLOC_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(KMEMALLOC_OBJ): $(KMEMALLOC_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kmemalloc.elf kmemalloc_user_embed.o

# compile and embed the /dev/kshell gate (kurono.kshtest=1). It checks that the rescue
# agent's command channel runs a diagnostic and refuses a destructive one. The kernel-side
# whitelist is a security boundary, so it needs this regression test.
$(KSHTEST_ELF): $(KSHTEST_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(KSHTEST_OBJ): $(KSHTEST_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kshtest.elf kshtest_user_embed.o

$(KSHRUN_ELF): $(KSHRUN_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $<
$(KSHRUN_OBJ): $(KSHRUN_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kshrun.elf kshrun_user_embed.o

$(KXFER_ELF): $(KXFER_SRC)
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -Os -s -Wall -o $@ $<
$(KXFER_OBJ): $(KXFER_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kxfer.elf kxfer_user_embed.o

$(RTOOLS_OBJ): $(RTOOLS_TAR)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/recovery_tools.tar
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  recovery_tools.tar recovery_tools_embed.o
	rm -f $(BUILD)/userprogs/recovery_tools.tar

$(GITHTTP_OBJ): $(GITHTTP_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/githttp.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  githttp.elf githttp_user_embed.o
	rm -f $(BUILD)/userprogs/githttp.elf

$(CURL_OBJ): $(CURL_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/curl.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  curl.elf curl_user_embed.o
	rm -f $(BUILD)/userprogs/curl.elf

$(GIT_OBJ): $(GIT_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/git.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  git.elf git_user_embed.o
	rm -f $(BUILD)/userprogs/git.elf

$(BASH_OBJ): $(BASH_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/bash.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  bash.elf bash_user_embed.o
	rm -f $(BUILD)/userprogs/bash.elf

$(BBOX_OBJ): $(BBOX_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/busybox.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  busybox.elf busybox_user_embed.o

# compile + embed the ai recovery client (kurono.dsai=1). musl-static against
# the vendored bearssl. -idirafter for BOTH include paths: a plain -I/usr/include
# jumps ahead of musl's own headers and you compile glibc's stdint.h against
# musl's libc.
$(DSAI_ELF): $(DSAI_SRC) $(USERPROGS_DIR)/ds_tas.h
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $< \
	  -idirafter $(BEARSSL_DIR)/inc -idirafter /usr/include \
	  $(BEARSSL_DIR)/libbearssl.a
$(DSAI_OBJ): $(DSAI_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  dsai.elf dsai_user_embed.o

# kfetch: same toolchain recipe as dsai above.
$(KFETCH_ELF): $(KFETCH_SRC) $(USERPROGS_DIR)/kf_tas.h
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $< \
	  -idirafter $(BEARSSL_DIR)/inc -idirafter /usr/include \
	  $(BEARSSL_DIR)/libbearssl.a
$(KFETCH_OBJ): $(KFETCH_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kfetch.elf kfetch_user_embed.o

# kapk: same toolchain recipe as kfetch.
$(KAPK_ELF): $(KAPK_SRC) $(USERPROGS_DIR)/kapk_keys.h
	@mkdir -p $(dir $@)
	$(MUSLCC) -static -no-pie -O2 -Wall -o $@ $< -I$(USERPROGS_DIR) \
	  -idirafter $(BEARSSL_DIR)/inc -idirafter /usr/include \
	  $(BEARSSL_DIR)/libbearssl.a
$(KAPK_OBJ): $(KAPK_ELF)
	@mkdir -p $(dir $@)
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kapk.elf kapk_user_embed.o

# the builder vm's kit (tools/linuxget/kit/README layout): kit files at the top,
# the two overlays and initramfs inits as the developer scripts use them, and
# kwl-proxy / kwl-audio / kxfer built static here (the guest has no compiler
# when it is built). root owned, mtime 0, so the tar is the same every build.
$(GUESTKIT_TAR): $(GUESTKIT_SRCS) $(KXFER_ELF)
	rm -rf $(GUESTKIT_DIR) && mkdir -p $(GUESTKIT_DIR)/bin
	cp -a $(SRC)/../tools/linuxget/kit/. $(GUESTKIT_DIR)/
	mkdir -p $(GUESTKIT_DIR)/overlay-alpine $(GUESTKIT_DIR)/overlay-debian
	cp -a $(SRC)/../tools/alpine_guest/overlay/. $(GUESTKIT_DIR)/overlay-alpine/
	rm -f $(GUESTKIT_DIR)/overlay-alpine/usr/bin/kwl-audio
	cp -a $(SRC)/../tools/debian_guest/overlay/. $(GUESTKIT_DIR)/overlay-debian/
	cp $(SRC)/../tools/alpine_guest/scripts/init.sh $(GUESTKIT_DIR)/alpine-init.sh
	cp $(SRC)/../tools/debian_guest/initramfs_init.sh $(GUESTKIT_DIR)/debian-init.sh
	$(MUSLCC) -static -O2 -Wall -o $(GUESTKIT_DIR)/bin/kwl-proxy $(SRC)/../tools/debian_guest/src/kwl-proxy.c
	$(MUSLCC) -static -O2 -Wall -o $(GUESTKIT_DIR)/bin/kwl-audio $(SRC)/../tools/debian_guest/src/kwl-audio.c
	cp $(KXFER_ELF) $(GUESTKIT_DIR)/bin/kxfer
	chmod 755 $(GUESTKIT_DIR)/bin/* $(GUESTKIT_DIR)/init $(GUESTKIT_DIR)/*.sh $(GUESTKIT_DIR)/udhcpc.script
	cd $(GUESTKIT_DIR) && tar --format=ustar --owner=0 --group=0 --numeric-owner --mtime=@0 --sort=name \
	  -cf $(abspath $(GUESTKIT_TAR)) .
$(OWNKIT_TAR): $(OWNKIT_SRCS)
	rm -rf $(OWNKIT_DIR) && mkdir -p $(OWNKIT_DIR)
	cp $(SRC)/../tools/ownlinux/init $(SRC)/../tools/ownlinux/agent $(SRC)/../tools/ownlinux/net.sh $(SRC)/../tools/ownlinux/udhcpc.script $(OWNKIT_DIR)/
	cp $(SRC)/../tools/ownlinux/bin/kunzstd $(OWNKIT_DIR)/kunzstd
	cp $(SRC)/../tools/guest_sync/kurono-init $(OWNKIT_DIR)/kurono-init
	cp $(SRC)/../tools/guest_sync/kurono-proxy-sync $(OWNKIT_DIR)/kurono-proxy-sync
	cp $(SRC)/../tools/debian_guest/overlay/usr/sbin/kurono-init $(OWNKIT_DIR)/kurono-kurono-init.sh
	cp $(SRC)/../tools/alpine_guest/overlay/etc/init.d/kwl-proxy $(OWNKIT_DIR)/kwl-proxy.initd
	$(MUSLCC) -static -Os -Wall -s -o $(OWNKIT_DIR)/kwl-proxy $(SRC)/../tools/debian_guest/src/kwl-proxy.c
	chmod 755 $(OWNKIT_DIR)/*
	cd $(OWNKIT_DIR) && tar --format=ustar --owner=0 --group=0 --numeric-owner --mtime=@0 --sort=name -cf $(abspath $(OWNKIT_TAR)) .
$(OWNKIT_OBJ): $(OWNKIT_TAR)
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  ownkit.tar ownkit_embed.o
$(GUESTKIT_OBJ): $(GUESTKIT_TAR)
	cd $(BUILD) && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  guestkit.tar guestkit_embed.o

# wrap the api key as its own blob. built ONLY when DSAI_KEY_FILE exists, so
# the default image contains no key at all.
$(BUILD)/userprogs/dsai_key_embed.o: $(DSAI_KEY_FILE)
	@mkdir -p $(dir $@)
	cp $(DSAI_KEY_FILE) $(BUILD)/userprogs/dsai_key.bin
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  dsai_key.bin dsai_key_embed.o
	rm -f $(BUILD)/userprogs/dsai_key.bin

# embed the dynamic musl pie blob (first ld-kurono dynamic-load test)
$(DYNTEST_OBJ): $(DYNTEST_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/dyntest.elf
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  dyntest.elf dyntest_user_embed.o
	rm -f $(BUILD)/userprogs/dyntest.elf

# embed musl libc.so so ld-kurono can resolve the dynamic pie's DT_NEEDED
$(MUSL_LIBC_OBJ): $(MUSL_LIBC_SO)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/musl_libc.so
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  musl_libc.so musl_libc_user_embed.o
	rm -f $(BUILD)/userprogs/musl_libc.so

# embed libfoo.so - the dyntest pie's extra DT_NEEDED (file-backed mmap test)
$(LIBFOO_OBJ): $(LIBFOO_SO)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/libfoo.so
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  libfoo.so libfoo_user_embed.o
	rm -f $(BUILD)/userprogs/libfoo.so

# kpy is C with no libc. It is linked without PIE, with user.ld at 0x40100000.
$(KPY_ELF): $(KPY_C_SRC) $(USERPROGS_DIR)/user.ld
	@mkdir -p $(dir $@)
	gcc -m64 -static -nostdlib -nostartfiles -ffreestanding \
	    -fno-pic -fno-pie -no-pie -fno-stack-protector -fno-asynchronous-unwind-tables \
	    -mno-red-zone -mno-sse -mno-mmx -O2 -Wall -Wextra \
	    -T $(USERPROGS_DIR)/user.ld \
	    $(KPY_C_SRC) -o $@

$(KPY_OBJ): $(KPY_ELF)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/userprogs/kpython.elf.bin
	cd $(BUILD)/userprogs && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kpython.elf.bin kpython_user_embed.o
	rm -f $(BUILD)/userprogs/kpython.elf.bin
# the touchpad engine lives with the driver container's sources
$(BUILD)/kernel/tp_engine_unit.o: $(SRC)/../kld/input/tp_engine.c $(SRC)/../kld/input/tp_engine.h

$(BUILD)/%.o: $(SRC)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# kos swap (system/kswap.cpp): the interface stamps of this kernel, the same ones the ring-3 apps and
# the kld containers carry. written only when they change, so nothing is rebuilt otherwise.
$(BUILD)/.abi_stamp: FORCE
	@mkdir -p $(BUILD)
	@echo '$(KURONO_APP_ABI) $(KURONO_KLD_ABI)' | cmp -s - $@ || echo '$(KURONO_APP_ABI) $(KURONO_KLD_ABI)' > $@
$(BUILD)/system/kswap.o: $(BUILD)/.abi_stamp
$(BUILD)/system/kswap.o: CXXFLAGS += -DKURONO_APP_ABI=\"$(KURONO_APP_ABI)\" -DKURONO_KLD_ABI=\"$(KURONO_KLD_ABI)\"

# vendored lwext4 C sources (journal replay bridge).
$(BUILD)/third_party/lwext4/%.o: $(SRC)/third_party/lwext4/src/%.c \
		$(wildcard $(LWEXT4_PORT_DIR)/include/*.h) \
		$(wildcard $(LWEXT4_DIR)/include/*.h) \
		$(wildcard $(LWEXT4_DIR)/include/misc/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(LWEXT4_CFLAGS) -c $< -o $@

# the C++ bridge needs lwext4's headers plus the freestanding libc shims.
$(BUILD)/third_party/lwext4_port/lwext4_port.o: $(SRC)/third_party/lwext4_port/lwext4_port.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -DCONFIG_USE_DEFAULT_CFG=1 -DCONFIG_USE_USER_MALLOC=1 \
		-DCONFIG_HAVE_OWN_ERRNO=1 -DCONFIG_HAVE_OWN_ASSERT=1 \
		-DCONFIG_DEBUG_PRINTF=0 -DCONFIG_DEBUG_ASSERT=0 \
		-DCONFIG_BLOCK_DEV_CACHE_SIZE=16 \
		-I$(LWEXT4_PORT_DIR)/include -I$(LWEXT4_DIR)/include -c $< -o $@

$(BUILD)/ui/kcast.o: $(SRC)/ui/kcast.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

# Files exercised from interrupt context - disable SSE codegen so the
# compiler doesn't emit movaps/movdqa that fault on partially-aligned
# kernel stack/heap when reached via int 0x80. Graphics inline asm
# uses xmm explicitly, so we can't apply this globally.
$(BUILD)/fs/kvfs.o: $(SRC)/fs/kvfs.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/fs/mount_table.o: $(SRC)/fs/mount_table.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/fs/vfs_walk.o: $(SRC)/fs/vfs_walk.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/proc/stallrec.o: $(SRC)/proc/stallrec.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/proc/stress.o: $(SRC)/proc/stress.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/proc/scheduler.o: $(SRC)/proc/scheduler.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/proc/kernel_processes.o: $(SRC)/proc/kernel_processes.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/linux/linux_syscall.o: $(SRC)/linux/linux_syscall.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@
$(BUILD)/linux/ls_inotify.o: $(SRC)/linux/ls_inotify.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@
$(BUILD)/linux/ls_netlink.o: $(SRC)/linux/ls_netlink.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@
$(BUILD)/linux/ls_pcache.o: $(SRC)/linux/ls_pcache.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@
$(BUILD)/linux/ls_filemap.o: $(SRC)/linux/ls_filemap.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@
$(BUILD)/linux/ls_e4map.o: $(SRC)/linux/ls_e4map.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@
$(BUILD)/linux/ls_mm.o: $(SRC)/linux/ls_mm.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/linux/ls_proc.o: $(SRC)/linux/ls_proc.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/linux/ls_seccomp.o: $(SRC)/linux/ls_seccomp.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/linux/ls_async.o: $(SRC)/linux/ls_async.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/linux/ls_proclim.o: $(SRC)/linux/ls_proclim.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/linux/ls_fs.o: $(SRC)/linux/ls_fs.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/linux/ls_ipc.o: $(SRC)/linux/ls_ipc.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/linux/ls_fifo.o: $(SRC)/linux/ls_fifo.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/linux/ls_sig.o: $(SRC)/linux/ls_sig.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/linux/klkl_mount.o: $(SRC)/linux/klkl_mount.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@


$(BUILD)/linux/linux_syscall_x64.o: $(SRC)/linux/linux_syscall_x64.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/kernel/userspace.o: $(SRC)/kernel/userspace.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/kernel/elf_loader.o: $(SRC)/kernel/elf_loader.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/hal/hal.o: $(SRC)/hal/hal.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

# SerialLogger runs from every context, including the irq and exception paths. The string
# literal buffer init in LogHex64 can be vectorised into movaps %xmm0,(%rsp). On the
# misaligned irq stack that faults with a general protection fault, and it took down boots
# when the futex sweep logged a wedge.
$(BUILD)/drivers/serial.o: $(SRC)/drivers/serial.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

# smp carries the ap timer preempt + tlb ipi handlers (isr context).
$(BUILD)/proc/smp.o: $(SRC)/proc/smp.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@
# lockdep-lite slow paths can run from irq-context spinlocks.
$(BUILD)/proc/lockcheck.o: $(SRC)/proc/lockcheck.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

# freeze recorder: runs from timer/nmi/irq context
$(BUILD)/system/freezerec.o: $(SRC)/system/freezerec.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

# vmm's hardened page walks now run from the futex sweep (irq context).
$(BUILD)/kernel/vmm.o: $(SRC)/kernel/vmm.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

# Task Manager Refresh runs every 300 frames from GUIProcessEntry (a
# kernel process). Its SortProcesses bubble-sort vectorises the
# TMProcess struct swap into movaps which fault when the kernel
# process stack drifts off 16-byte alignment.  Force scalar codegen.
$(BUILD)/apps/task_manager.o: $(SRC)/apps/task_manager.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

# Video player runs every frame from GUIProcess and decodes JPEGs via
# stb_image which contains aligned SSE intrinsics.  Same alignment risk
# as task_manager - disable codegen-emitted SSE.
$(BUILD)/media/video_player.o: $(SRC)/media/video_player.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

$(BUILD)/apps/denji_app.o: $(SRC)/apps/denji_app.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -c $< -o $@

# stb_image decoders contain optional SSE2 paths and emit aligned
# movdqa when SSE codegen is enabled.  Kernel-context JPEG decode
# during denji playback hit those instructions with a slightly
# misaligned stack.  Force scalar build.
$(BUILD)/third_party/stb_image_glue.o: $(SRC)/third_party/stb_image_glue.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -mno-sse -mno-mmx -DSTBI_NO_SIMD -c $< -o $@

# Create build directories
dirs:
	@mkdir -p $(BUILD)/kernel $(BUILD)/hal $(BUILD)/drivers $(BUILD)/proc \
	          $(BUILD)/fs $(BUILD)/shell $(BUILD)/kcl $(BUILD)/security \
	          $(BUILD)/packages $(BUILD)/net $(BUILD)/media $(BUILD)/ui \
	          $(BUILD)/apps $(BUILD)/system $(BUILD)/tests $(BUILD)/boot \
	          $(BUILD)/third_party $(BUILD)/third_party/lwext4 \
	          $(BUILD)/third_party/lwext4_port $(BUILD)/linux $(BUILD)/virt

debian-rootfs:
	sh ../tools/build_debian_rootfs.sh

# Standalone EFI Loader
#    Bypasses GRUB multiboot2 - loads kurono.elf directly via EFI
#    protocols.  Memory allocated as EfiLoaderCode (executable).
efi: dirs $(EFI_APP) $(EFI_APP_EMERGENCY) $(EFI_APP_SETUP)
	@echo "  EFI loader: $(EFI_APP)"
	@echo "  EFI emergency loader: $(EFI_APP_EMERGENCY)"

$(BUILD)/boot/efi_loader.o: $(SRC)/boot/efi_loader.c
	@mkdir -p $(dir $@)
	$(EFI_CC) $(EFI_CFLAGS) -DKURONO_EFI_CMDLINE='"efi kurono.autologin=1"' -c $< -o $@

$(BUILD)/boot/efi_loader_emergency.o: $(SRC)/boot/efi_loader.c
	@mkdir -p $(dir $@)
	$(EFI_CC) $(EFI_CFLAGS) -DKURONO_EFI_CMDLINE='"efi kurono_mode=emergency kurono.text=1"' -c $< -o $@

# separate test loader for the intel display acceleration work. it is never
# copied over the default boot efi and carries the test flags in its command
# line (copy it to EFI/KURONO/GPUTEST.EFI and pick it in the boot menu).
$(BUILD)/boot/efi_loader_gpu.o: $(SRC)/boot/efi_loader.c
	@mkdir -p $(dir $@)
	$(EFI_CC) $(EFI_CFLAGS) -DKURONO_EFI_CMDLINE='"efi kurono.autologin=1 kurono.uiscale=100 kurono.wpdamage=1 kurono.igpu.accel=1 kurono.igpu.flip=1 kurono.igpu.flip.copy=1"' -c $< -o $@

$(BUILD)/boot/efi_loader_gpu.so: $(BUILD)/boot/efi_loader_gpu.o $(BUILD)/boot/kernel_embed.o
	$(EFI_LD) $(EFI_LDFLAGS) $(EFI_CRT0) $^ $(EFI_LIBS) -o $@

$(EFI_APP_GPU): $(BUILD)/boot/efi_loader_gpu.so
	$(EFI_OBJCOPY) -j .text -j .sdata -j .data -j .rodata -j .dynamic \
	    -j .dynsym -j .rel -j .rela -j .rel.* -j .rela.* -j .reloc \
	    -O pei-x86-64 --subsystem efi-app $< $@

gpu-efi: dirs $(EFI_APP_GPU)
	@echo "  EFI gpu test loader: $(EFI_APP_GPU)"

# the setup loader: the iso's "Kurono Setup" boots the installer kernel through
# this on uefi machines instead of grub multiboot2 (which never worked well on
# real hardware). it embeds kurono.elf (the installer kernel, ~370 MB) under
# the same _binary_kurono_elf_* symbols, from its own folder.
$(BUILD)/boot/efi_loader_setup.o: $(SRC)/boot/efi_loader.c
	@mkdir -p $(dir $@)
	$(EFI_CC) $(EFI_CFLAGS) -DKURONO_EFI_CMDLINE='"efi kurono.installer=1 kurono.autologin=1"' -c $< -o $@

$(BUILD)/boot/setup_embed/kernel_embed.o: $(KERNEL)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/boot/setup_embed/kurono.elf && \
	cd $(BUILD)/boot/setup_embed && $(EFI_OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	    kurono.elf kernel_embed.o && rm -f kurono.elf

$(BUILD)/boot/efi_loader_setup.so: $(BUILD)/boot/efi_loader_setup.o $(BUILD)/boot/setup_embed/kernel_embed.o
	$(EFI_LD) $(EFI_LDFLAGS) $(EFI_CRT0) $^ $(EFI_LIBS) -o $@

$(EFI_APP_SETUP): $(BUILD)/boot/efi_loader_setup.so
	$(EFI_OBJCOPY) -j .text -j .sdata -j .data -j .rodata -j .dynamic \
	    -j .dynsym -j .rel -j .rela -j .rel.* -j .rela.* -j .reloc \
	    -O pei-x86-64 --subsystem efi-app $< $@

# ISO file-mode loaders (the kernel is a file, not linked in)
# Same loader source, KURONO_EFI_KERNEL_FILE names the kernel file it reads on
# the ISO's FAT ESP. No kernel_embed.o in the link, so each loader is ~90 KB.
$(BUILD)/boot/efi_loader_file.o: $(SRC)/boot/efi_loader.c
	@mkdir -p $(dir $@)
	$(EFI_CC) $(EFI_CFLAGS) -DKURONO_EFI_CMDLINE='"efi kurono.autologin=1"' \
	    -DKURONO_EFI_KERNEL_FILE='L"\\boot\\kurono_base.elf"' -c $< -o $@

$(BUILD)/boot/efi_loader_emergency_file.o: $(SRC)/boot/efi_loader.c
	@mkdir -p $(dir $@)
	$(EFI_CC) $(EFI_CFLAGS) -DKURONO_EFI_CMDLINE='"efi kurono_mode=emergency kurono.text=1"' \
	    -DKURONO_EFI_KERNEL_FILE='L"\\boot\\kurono_base.elf"' -c $< -o $@

$(BUILD)/boot/efi_loader_setup_file.o: $(SRC)/boot/efi_loader.c
	@mkdir -p $(dir $@)
	$(EFI_CC) $(EFI_CFLAGS) -DKURONO_EFI_CMDLINE='"efi kurono.installer=1 kurono.autologin=1"' \
	    -DKURONO_EFI_KERNEL_FILE='L"\\boot\\kurono.elf"' \
	    -DKURONO_EFI_MODULE_FILE='L"\\boot\\kurono_base.elf"' -c $< -o $@

$(BUILD)/boot/efi_loader_file.so: $(BUILD)/boot/efi_loader_file.o
	$(EFI_LD) $(EFI_LDFLAGS) $(EFI_CRT0) $^ $(EFI_LIBS) -o $@

$(BUILD)/boot/efi_loader_emergency_file.so: $(BUILD)/boot/efi_loader_emergency_file.o
	$(EFI_LD) $(EFI_LDFLAGS) $(EFI_CRT0) $^ $(EFI_LIBS) -o $@

$(BUILD)/boot/efi_loader_setup_file.so: $(BUILD)/boot/efi_loader_setup_file.o
	$(EFI_LD) $(EFI_LDFLAGS) $(EFI_CRT0) $^ $(EFI_LIBS) -o $@

# the installed system's loaders: read \KURONO.ELF from the KURONO volume the
# installer writes (root of the KURONO partition, root of the recovery one). the
# CMDLINE is the same as the embedded ones above, so the installed loader
# behaves exactly as before; only the kernel source differs.
$(BUILD)/boot/efi_loader_inst_file.o: $(SRC)/boot/efi_loader.c
	@mkdir -p $(dir $@)
	$(EFI_CC) $(EFI_CFLAGS) -DKURONO_EFI_CMDLINE='"efi kurono.autologin=1"' \
	    -DKURONO_EFI_KERNEL_FILE='L"\\KURONO.ELF"' -c $< -o $@

$(BUILD)/boot/efi_loader_inst_emergency_file.o: $(SRC)/boot/efi_loader.c
	@mkdir -p $(dir $@)
	$(EFI_CC) $(EFI_CFLAGS) -DKURONO_EFI_CMDLINE='"efi kurono_mode=emergency kurono.text=1"' \
	    -DKURONO_EFI_KERNEL_FILE='L"\\KURONO.ELF"' -c $< -o $@

$(BUILD)/boot/efi_loader_inst_file.so: $(BUILD)/boot/efi_loader_inst_file.o
	$(EFI_LD) $(EFI_LDFLAGS) $(EFI_CRT0) $^ $(EFI_LIBS) -o $@

$(BUILD)/boot/efi_loader_inst_emergency_file.so: $(BUILD)/boot/efi_loader_inst_emergency_file.o
	$(EFI_LD) $(EFI_LDFLAGS) $(EFI_CRT0) $^ $(EFI_LIBS) -o $@

$(EFI_APP_INST_FILE): $(BUILD)/boot/efi_loader_inst_file.so
	$(EFI_OBJCOPY) -j .text -j .sdata -j .data -j .rodata -j .dynamic \
	    -j .dynsym -j .rel -j .rela -j .rel.* -j .rela.* -j .reloc \
	    -O pei-x86-64 --subsystem efi-app $< $@

$(EFI_APP_INST_EMERGENCY_FILE): $(BUILD)/boot/efi_loader_inst_emergency_file.so
	$(EFI_OBJCOPY) -j .text -j .sdata -j .data -j .rodata -j .dynamic \
	    -j .dynsym -j .rel -j .rela -j .rel.* -j .rela.* -j .reloc \
	    -O pei-x86-64 --subsystem efi-app $< $@

$(EFI_APP_FILE): $(BUILD)/boot/efi_loader_file.so
	$(EFI_OBJCOPY) -j .text -j .sdata -j .data -j .rodata -j .dynamic \
	    -j .dynsym -j .rel -j .rela -j .rel.* -j .rela.* -j .reloc \
	    -O pei-x86-64 --subsystem efi-app $< $@

$(EFI_APP_EMERGENCY_FILE): $(BUILD)/boot/efi_loader_emergency_file.so
	$(EFI_OBJCOPY) -j .text -j .sdata -j .data -j .rodata -j .dynamic \
	    -j .dynsym -j .rel -j .rela -j .rel.* -j .rela.* -j .reloc \
	    -O pei-x86-64 --subsystem efi-app $< $@

$(EFI_APP_SETUP_FILE): $(BUILD)/boot/efi_loader_setup_file.so
	$(EFI_OBJCOPY) -j .text -j .sdata -j .data -j .rodata -j .dynamic \
	    -j .dynsym -j .rel -j .rela -j .rel.* -j .rela.* -j .reloc \
	    -O pei-x86-64 --subsystem efi-app $< $@

# GRUB standalone (its own FAT/chain modules embedded) with the menu embedded,
# so the ISO needs no ISO9660-parsing firmware: the firmware only has a FAT
# driver for the El Torito ESP, and GRUB + the kernels all live on that ESP.
$(BUILD)/boot/iso_grub.cfg: Makefile | dirs
	@mkdir -p $(dir $@)
	@echo 'set timeout=$(KURONO_GRUB_TIMEOUT)'                          > $@
	@echo 'set default=0'                                              >> $@
	@echo 'search --no-floppy --file --set=root /boot/kurono_efi.efi'  >> $@
	@echo 'menuentry "Kurono" {' >> $@
	@echo '    chainloader /boot/kurono_efi.efi $(KURONO_MENU_LOG)$(if $(KURONO_MENU_LOG), kurono.kld.bars=1 kurono.hwtrial=0 kurono.logname=KTEST)' >> $@
	@echo '    clear' >> $@   # grub's device path lines stayed up until the picture
	@echo '}' >> $@
	@echo 'menuentry "Kurono (test, without touchpad)" {' >> $@
	@echo '    echo "Loading Kurono without the touchpad driver..."' >> $@
	@echo '    chainloader /boot/kurono_efi.efi kurono.touchpad=0 kurono.hwtrial=0 $(KURONO_MENU_LOG) kurono.logname=KRESCUE' >> $@
	@echo '    clear' >> $@   # grub's device path lines stayed up until the picture
	@echo '}' >> $@
	@echo 'menuentry "Kurono (test, everything experimental)" {' >> $@
	@echo '    echo "Loading Kurono with the hypervisor and every experimental part..."' >> $@
	@echo '    chainloader /boot/kurono_efi.efi kurono.hyper=1 kurono.grubentry=1 kurono.acpimode=1 $(KURONO_MENU_LOG)$(if $(KURONO_MENU_LOG), kurono.logname=KEXP)' >> $@
	@echo '    clear' >> $@   # grub's device path lines stayed up until the picture
	@echo '}' >> $@
	@echo 'menuentry "Kurono (test, without extra drivers)" {' >> $@
	@echo '    echo "Loading Kurono without the hardware drivers..."' >> $@
	@echo '    chainloader /boot/kurono_efi.efi kurono.safe=1 $(KURONO_MENU_LOG)$(if $(KURONO_MENU_LOG), kurono.logname=KSAFE)' >> $@
	@echo '    clear' >> $@   # grub's device path lines stayed up until the picture
	@echo '}' >> $@
	@echo 'menuentry "Kurono (test, graphics chip shows the frames)" {' >> $@
	@echo '    echo "Loading Kurono with page flips on the graphics chip..."' >> $@
	@echo '    chainloader /boot/kurono_efi.efi $(KURONO_MENU_LOG)$(if $(KURONO_MENU_LOG), kurono.kld.bars=1 kurono.hwtrial=0) kurono.igpu.flip=1$(if $(KURONO_MENU_LOG), kurono.logname=KFLIP)' >> $@
	@echo '    clear' >> $@   # grub's device path lines stayed up until the picture
	@echo '}' >> $@
	@echo 'menuentry "Kurono (rescue mode)" {' >> $@
	@echo '    echo "Loading Kurono rescue mode..."' >> $@
	@echo '    chainloader /boot/kurono_emergency.efi $(KURONO_MENU_LOG)$(if $(KURONO_MENU_LOG), kurono.logname=KRESCUE)' >> $@
	@echo '    clear' >> $@   # grub's device path lines stayed up until the picture
	@echo '}' >> $@
ifneq ($(strip $(KURONO_MENU_LOG)),)
# the log on the screen from the first line on, instead of the boot picture
	@echo 'menuentry "Kurono with boot text" {' >> $@
	@echo '    echo "Loading Kurono with its log on the screen..."' >> $@
	@echo '    chainloader /boot/kurono_efi.efi kurono.bootdebug=1 $(KURONO_MENU_LOG) kurono.kld.bars=1 kurono.hwtrial=0 kurono.logname=KTEST' >> $@
	@echo '}' >> $@
endif
# a logging test image (KURONO_MENU_LOG=kurono.bootdebug=1) has no setup lines: its own
# partition is named KURONO, and the setup would offer to reinstall there
ifeq ($(strip $(KURONO_MENU_LOG)),)
	@echo 'menuentry "Kurono Setup" {'                                 >> $@
	@echo '    echo "Loading Kurono Setup (installer / first-setup)..."' >> $@
	@echo '    chainloader /boot/kurono_setup.efi'                     >> $@
	@echo '    clear' >> $@   # grub's device path lines stayed up until the picture
	@echo '}'                                                          >> $@
	@echo 'menuentry "Kurono Setup (without extra drivers)" {'        >> $@
	@echo '    echo "Loading Kurono Setup without the hardware drivers..."' >> $@
	@echo '    chainloader /boot/kurono_setup.efi kurono.safe=1'       >> $@
	@echo '    clear' >> $@   # grub's device path lines stayed up until the picture
	@echo '}'                                                          >> $@
endif

$(GRUB_STANDALONE): $(BUILD)/boot/iso_grub.cfg
	@mkdir -p $(dir $@)
	grub-mkstandalone -O x86_64-efi -o $@ \
	    --modules="part_msdos part_gpt fat normal search chain configfile echo all_video gfxterm" \
	    --locales= --fonts= "boot/grub/grub.cfg=$<"

# raw 1440x900 bgr, ordered pairs match the installer list.
WALL_FILES = $(foreach name,INK PRESS STILL SIGNAL SORBET OBSERV,$(addprefix $(BUILD)/pack/W$(name),L.BGR D.BGR))
$(WALL_FILES) &: ../tools/themes/bake.py $(wildcard ../tools/themes/*.wall.js)
	python3 ../tools/themes/bake.py $(BUILD)/pack

$(BUILD)/boot/WALLS.PAK: $(WALL_FILES)
	@mkdir -p $(@D)
	cat $^ > $@.tmp && mv $@.tmp $@

# The ISO's FAT ESP: GRUB + the three small file-mode loaders + both kernels
# (once each). xorriso stores this file once on the ISO and points the El
# Torito UEFI entry at it, so the ISO holds each big thing exactly once.
$(ISO_ESP): $(EFI_APP_FILE) $(EFI_APP_EMERGENCY_FILE) $(EFI_APP_SETUP_FILE) \
            $(KERNEL_BASE_MEDIA) $(KERNEL_MEDIA) $(GRUB_STANDALONE) $(BUILD)/boot/WALLS.PAK | pack
	@for t in mkfs.fat mmd mcopy truncate; do command -v $$t >/dev/null || { echo "ISO build needs $$t"; exit 1; }; done
	@set -e; \
	pack_b=0; if [ -d $(BUILD)/pack ]; then pack_b=$$(du -sb $(BUILD)/pack | cut -f1); fi; \
	sz=$$(stat -c %s $(GRUB_STANDALONE)); \
	for f in $(EFI_APP_FILE) $(EFI_APP_EMERGENCY_FILE) $(EFI_APP_SETUP_FILE) $(KERNEL_BASE_MEDIA) $(KERNEL_MEDIA) $(BUILD)/boot/WALLS.PAK; do sz=$$((sz + $$(stat -c %s $$f))); done; \
	sz=$$((sz + pack_b + 16*1048576 + 64*1048576 + 8*1024)); \
	mb=$$(( sz / 1048576 + 12 )); \
	rm -f $(ISO_ESP); truncate -s $${mb}M $(ISO_ESP); \
	mkfs.fat -F 32 -n KURONO $(ISO_ESP) >/dev/null; \
	export MTOOLS_SKIP_CHECK=1; \
	mmd -i $(ISO_ESP) ::EFI ::EFI/BOOT ::boot; \
	mcopy -i $(ISO_ESP) $(GRUB_STANDALONE) ::EFI/BOOT/BOOTX64.EFI; \
	mcopy -i $(ISO_ESP) $(EFI_APP_FILE) ::boot/kurono_efi.efi; \
	mcopy -i $(ISO_ESP) $(EFI_APP_EMERGENCY_FILE) ::boot/kurono_emergency.efi; \
	mcopy -i $(ISO_ESP) $(EFI_APP_SETUP_FILE) ::boot/kurono_setup.efi; \
	mcopy -i $(ISO_ESP) $(KERNEL_BASE_MEDIA) ::boot/kurono_base.elf; \
	mcopy -i $(ISO_ESP) $(KERNEL_MEDIA) ::boot/kurono.elf; \
	mcopy -i $(ISO_ESP) $(BUILD)/boot/WALLS.PAK ::boot/WALLS.PAK; \
	if [ -d $(BUILD)/pack ]; then mcopy -i $(ISO_ESP) $(BUILD)/pack/* ::/; fi; \
	printf 'Kurono live stick: this is the live system, nothing is installed here.\r\n' > $(BUILD)/boot/LIVEUSB.TXT; \
	mcopy -i $(ISO_ESP) $(BUILD)/boot/LIVEUSB.TXT ::LIVEUSB.TXT; \
	truncate -s 16M $(BUILD)/boot/KURONO.LOG; truncate -s 64M $(BUILD)/boot/KURONO.KFS; \
	mcopy -i $(ISO_ESP) $(BUILD)/boot/KURONO.LOG ::KURONO.LOG; \
	mcopy -i $(ISO_ESP) $(BUILD)/boot/KURONO.KFS ::KURONO.KFS; \
	python3 ../tools/kboot/mkkboot.py $(BUILD)/boot/KBOOT.CFG ""; \
	mcopy -i $(ISO_ESP) $(BUILD)/boot/KBOOT.CFG ::KBOOT.CFG; \
	rm -f $(BUILD)/boot/LIVEUSB.TXT $(BUILD)/boot/KURONO.LOG $(BUILD)/boot/KURONO.KFS $(BUILD)/boot/KBOOT.CFG; \
	echo "  ISO ESP: $(ISO_ESP) ($${mb}M)"

# Embed base kurono.elf as binary data inside the EFI loader
$(BUILD)/boot/kernel_embed.o: $(KERNEL_BASE)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/boot/kurono.elf && \
	cd $(BUILD)/boot && $(EFI_OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	    kurono.elf kernel_embed.o

# installer payload embeddings, linked only into the final kernel. In file mode the kernel the
# installer carries to write as \\KURONO.ELF is the stripped media copy with no DWARF, about 26 MB
# smaller. Only PT_LOAD is ever loaded, so the installed system behaves identically (its .symtab is
# kept).
ifeq ($(KURONO_ISO_FILE_KERNELS),0)
INSTALLER_KERNEL_SRC = $(KERNEL_BASE)
else
INSTALLER_KERNEL_SRC = $(KERNEL_BASE_MEDIA)
endif
INSTALLER_PAYLOAD_STAMP = $(BUILD)/boot/.installer_kernel_src
$(INSTALLER_PAYLOAD_STAMP): FORCE
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(INSTALLER_KERNEL_SRC)' | cmp -s - $@ || printf '%s\n' '$(INSTALLER_KERNEL_SRC)' > $@
$(BUILD)/boot/install_kernel_embed.o: $(INSTALLER_KERNEL_SRC) $(INSTALLER_PAYLOAD_STAMP)
	@mkdir -p $(dir $@)
	cp $(INSTALLER_KERNEL_SRC) $(BUILD)/boot/kurono_installer_kernel.elf && \
	cd $(BUILD)/boot && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kurono_installer_kernel.elf install_kernel_embed.o

$(BUILD)/boot/efi_loader.so: $(BUILD)/boot/efi_loader.o $(BUILD)/boot/kernel_embed.o
	$(EFI_LD) $(EFI_LDFLAGS) $(EFI_CRT0) $^ $(EFI_LIBS) -o $@

$(BUILD)/boot/efi_loader_emergency.so: $(BUILD)/boot/efi_loader_emergency.o $(BUILD)/boot/kernel_embed.o
	$(EFI_LD) $(EFI_LDFLAGS) $(EFI_CRT0) $^ $(EFI_LIBS) -o $@

# binutils 2.46 removed the efi-app-x86_64 bfd alias; pei-x86-64 + efi-app subsystem is the replacement
$(EFI_APP): $(BUILD)/boot/efi_loader.so
	$(EFI_OBJCOPY) -j .text -j .sdata -j .data -j .rodata -j .dynamic \
	    -j .dynsym -j .rel -j .rela -j .rel.* -j .rela.* -j .reloc \
	    -O pei-x86-64 --subsystem efi-app $< $@

$(BUILD)/boot/install_efi_embed.o: $(EFI_APP)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/boot/kurono_installer_efi.efi && \
	cd $(BUILD)/boot && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kurono_installer_efi.efi install_efi_embed.o

# binutils 2.46 removed the efi-app-x86_64 bfd alias; pei-x86-64 + efi-app subsystem is the replacement
$(EFI_APP_EMERGENCY): $(BUILD)/boot/efi_loader_emergency.so
	$(EFI_OBJCOPY) -j .text -j .sdata -j .data -j .rodata -j .dynamic \
	    -j .dynsym -j .rel -j .rela -j .rel.* -j .rela.* -j .reloc \
	    -O pei-x86-64 --subsystem efi-app $< $@

$(BUILD)/boot/install_efi_emergency_embed.o: $(EFI_APP_EMERGENCY)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/boot/kurono_installer_emergency.efi && \
	cd $(BUILD)/boot && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kurono_installer_emergency.efi install_efi_emergency_embed.o

# the same two symbols, but from the small file-mode loaders: the installer then
# writes ~92 KB loaders and the kernel file, so kurono.elf carries the base
# kernel once instead of three times.
$(BUILD)/boot/install_efi_inst_embed.o: $(EFI_APP_INST_FILE)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/boot/kurono_installer_efi.efi && \
	cd $(BUILD)/boot && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kurono_installer_efi.efi install_efi_inst_embed.o

$(BUILD)/boot/install_efi_inst_emergency_embed.o: $(EFI_APP_INST_EMERGENCY_FILE)
	@mkdir -p $(dir $@)
	cp $< $(BUILD)/boot/kurono_installer_emergency.efi && \
	cd $(BUILD)/boot && $(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	  kurono_installer_emergency.efi install_efi_inst_emergency_embed.o

# Bootable ISO
# Default (KURONO_ISO_FILE_KERNELS=1): the kernels are files on the ISO's FAT
# ESP and the small loaders read them through EFI Simple File System, so each
# kernel is stored once. KURONO_ISO_FILE_KERNELS=0 builds the old ISO, where
# every loader has the kernel linked in.
ifeq ($(KURONO_ISO_FILE_KERNELS),0)
iso: all efi pack
	@mkdir -p $(ISO_DIR)/boot/grub
# uefi-only iso: the installer kernel is inside kurono_setup.efi, so there is no bios copy.
# A separate bios iso comes with the release.
	rm -f $(ISO_DIR)/boot/kurono.elf
	cp $(KERNEL_BASE) $(ISO_DIR)/boot/kurono_base.elf
	cp $(EFI_APP) $(ISO_DIR)/boot/kurono_efi.efi
	cp $(EFI_APP_EMERGENCY) $(ISO_DIR)/boot/kurono_emergency.efi
	cp $(EFI_APP_SETUP) $(ISO_DIR)/boot/kurono_setup.efi
	@echo 'insmod all_video'                                            > $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'insmod multiboot2'                                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'insmod multiboot'                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'insmod efi_gop'                                             >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'insmod efi_uga'                                             >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'insmod vbe'                                                 >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'insmod gfxterm'                                             >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'insmod chain'                                               >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'set gfxmode=auto'                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'terminal_output gfxterm'                                    >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'set timeout=$(KURONO_GRUB_TIMEOUT)'                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo ''                                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '# Auto-select Kurono on UEFI, Multiboot2 on BIOS'      >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'if [ "$$grub_platform" = "efi" ]; then'                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    set default=0'                                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'else'                                                       >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    set default=$(KURONO_BIOS_DEFAULT)'                      >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'fi'                                                         >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo ''                                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'menuentry "Kurono" {'                       >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Loading Kurono EFI Loader..."'                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    chainloader /boot/kurono_efi.efi'                        >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '}'                                                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo ''                                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'menuentry "Kurono (rescue mode)" {'                    >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Loading Kurono Emergency EFI Loader..."'          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    chainloader /boot/kurono_emergency.efi'                  >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '}'                                                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo ''                                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'menuentry "Kurono (older start method)" {'                       >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Loading Kurono OS kernel (multiboot2)..."'         >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    set gfxpayload=keep'                                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    multiboot2 /boot/kurono_base.elf $(if $(filter 1,$(KURONO_AUTOLOGIN)),kurono.autologin=1,) $(if $(strip $(KURONO_GUI_RUN)),kurono.gui.run="$(KURONO_GUI_RUN)",) $(KURONO_FF_APTHREADS) $(KURONO_EXTRA_CMDLINE)' >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Kernel loaded OK. Booting..."'                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    boot'                                                    >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '}'                                                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo ''                                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'menuentry "Kurono Setup" {'                                 >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Loading Kurono Setup (installer / first-setup)..."' >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    set gfxpayload=keep'                                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    if [ "$$grub_platform" = "efi" ]; then'                 >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '        chainloader /boot/kurono_setup.efi'                 >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    else'                                                   >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '        echo "Kurono Setup needs a UEFI machine (this iso is uefi only)."' >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    fi'                                                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Setup kernel loaded OK. Booting..."'              >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    boot'                                                    >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '}'                                                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo ''                                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'menuentry "Kurono Setup (without extra drivers)" {'                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Loading Kurono Setup without the hardware drivers..."' >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    set gfxpayload=keep'                                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    if [ "$$grub_platform" = "efi" ]; then'                 >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '        chainloader /boot/kurono_setup.efi kurono.safe=1'  >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    else'                                                   >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '        echo "Kurono Setup needs a UEFI machine (this iso is uefi only)."' >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    fi'                                                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Setup kernel loaded OK. Booting..."'              >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    boot'                                                    >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '}'                                                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo ''                                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'menuentry "Kurono rescue mode (older start method)" {'             >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Loading Kurono Emergency kernel (multiboot2)..."' >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    set gfxpayload=text'                                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    multiboot2 /boot/kurono_base.elf kurono_mode=emergency kurono.text=1' >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Emergency kernel loaded OK. Booting..."'          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    boot'                                                    >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '}'                                                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo ''                                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'menuentry "Kurono command line only" {'                   >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Loading Kurono CLI kernel (multiboot2)..."'       >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    set gfxpayload=text'                                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    multiboot2 /boot/kurono_base.elf $(KURONO_CLI_CMDLINE)'  >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "CLI kernel loaded OK. Booting..."'                >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    boot'                                                    >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '}'                                                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo ''                                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'menuentry "Kurono (oldest start method)" {'                       >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Loading Kurono OS kernel (multiboot1)..."'         >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    set gfxpayload=keep'                                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    multiboot /boot/kurono_base.elf'                         >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Kernel loaded OK. Booting..."'                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    boot'                                                    >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '}'                                                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo ''                                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'menuentry "Kurono with start messages" {'             >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    set debug=all'                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    set pager=1'                                             >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "=== GRUB DEBUG MODE ==="'                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Loading multiboot2 module..."'                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    insmod multiboot2'                                       >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Setting gfxpayload..."'                            >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    set gfxpayload=keep'                                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Loading kernel ELF..."'                            >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    multiboot2 /boot/kurono_base.elf'                             >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Kernel loaded. Press any key to boot..."'          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    sleep 5'                                                 >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    boot'                                                    >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '}'                                                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo ''                                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'menuentry "Kurono text screen only" {'       >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Text mode boot..."'                                >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    set gfxpayload=text'                                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    multiboot2 /boot/kurono_base.elf kurono_mode=text kurono.text=1' >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    boot'                                                    >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '}'                                                          >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo ''                                                           >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo 'menuentry "Kurono (keep the screen mode)" {'                  >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    echo "Keep mode boot..."'                                >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    set gfxpayload=keep'                                     >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    multiboot2 /boot/kurono_base.elf'                             >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '    boot'                                                    >> $(ISO_DIR)/boot/grub/grub.cfg
	@echo '}'                                                          >> $(ISO_DIR)/boot/grub/grub.cfg
	grub-mkrescue -o $(ISO) $(ISO_DIR)
	@mkdir -p ../iso
	cp $(ISO) $(ISO_ALT)
	@echo "  Bootable ISO: $(ISO)"
	@echo "  Copy: $(ISO_ALT)"
else
iso: all pack $(ISO_ESP)
	rm -rf $(ISO_FILE_DIR)
	@mkdir -p $(ISO_FILE_DIR)
	cp $(ISO_ESP) $(ISO_FILE_DIR)/efi.img
	xorriso -as mkisofs -o $(ISO) -R -J \
	    --efi-boot efi.img -efi-boot-part --efi-boot-image $(ISO_FILE_DIR)
	@mkdir -p ../iso
	cp $(ISO) $(ISO_ALT)
	@echo "  Bootable ISO (file kernels): $(ISO)"
	@echo "  Copy: $(ISO_ALT)"
endif

# usbimg: a flashable usb stick image, ../build/kurono-usb.img
# one gpt disk, one fat32 partition named KURONO (efi system type, so every
# uefi firmware boots it). it holds exactly what the installer writes: the efi
# loader as EFI/BOOT/BOOTX64.EFI (and EFI/KURONO), the emergency loader, the
# kernel as \KURONO.ELF, the log and the KURONO.KFS store, plus the asset pack
# from ../build/pack. with KURONO_ISO_FILE_KERNELS=1 the loaders are the small
# file-mode ones that read \KURONO.ELF (same pair installer_disk writes), so the
# stick carries the base kernel once instead of three times; =0 keeps the old
# embedded loaders. the size is computed from the inputs. needs sgdisk,
# mkfs.fat and mtools (mmd, mcopy); no root, no loop devices.
#   make usbimg                       (USB_PACK=0 leaves the asset pack out)
#   sudo dd if=../build/kurono-usb.img of=/dev/sdX bs=4M conv=fsync status=progress
# WARNING: dd erases everything on /dev/sdX. check the device name with lsblk
# first, and never point it at a disk you want to keep.
USB_IMG    = $(BUILD)/kurono-usb.img
USB_DIR    = $(BUILD)/usbimg
USB_KFS_MB ?= 64
USB_PACK   ?= 1
# USB_FLAGS: kernel flags for every start of the stick (KFLAGS.TXT on it).
# USB_FIRST_FLAGS: only for its first start. USB_TYPE=0700 makes windows show the
# stick with a drive letter, so its KURONO.LOG can be opened there. the stick for a
# machine nobody has seen yet: read only first, then the real thing:
#   make usbimg USB_TYPE=0700 USB_FLAGS="kurono.diskguard=1 kurono.kld.iommu=on" \
#        USB_FIRST_FLAGS="kurono.kld.iommu=report"
USB_FLAGS       ?=
USB_FIRST_FLAGS ?=
USB_TYPE        ?= EF00

# what goes on the stick: the installed system's loaders + \KURONO.ELF in file
# mode, or the embedded loaders in =0 mode.
ifeq ($(KURONO_ISO_FILE_KERNELS),0)
USB_LOADER           = $(EFI_APP)
USB_LOADER_EMERGENCY = $(EFI_APP_EMERGENCY)
USB_KERNEL           =
USB_DEPS             = efi
else
USB_LOADER           = $(EFI_APP_INST_FILE)
USB_LOADER_EMERGENCY = $(EFI_APP_INST_EMERGENCY_FILE)
USB_KERNEL           = $(KERNEL_BASE_MEDIA)
USB_DEPS             = $(EFI_APP_INST_FILE) $(EFI_APP_INST_EMERGENCY_FILE) $(KERNEL_BASE_MEDIA)
endif

# USB_SETUP=1: the installer beside the live system on one stick, with a grub menu for both
# (tools/stick/grub.cfg).
USB_SETUP ?= 0
# only where the clip is there; without it the first page draws a gradient
USB_CLIP  = $(wildcard $(SRC)/assets/setup/setup_g2560x1600.kvd)
USB_GRUB  = $(BUILD)/boot/stick_grubx64.efi
USB_SETUP_DEPS = $(if $(filter 1,$(USB_SETUP)),$(USB_GRUB) $(EFI_APP_SETUP_FILE) $(KERNEL_MEDIA) $(USB_CLIP) $(BUILD)/boot/WALLS.PAK,)
$(USB_GRUB): ../tools/stick/grub.cfg
	@mkdir -p $(dir $@)
	grub-mkstandalone -O x86_64-efi -o $@ \
	    --modules="part_msdos part_gpt fat normal search search_fs_file chain configfile echo test all_video gfxterm" \
	    --locales= --fonts= "boot/grub/grub.cfg=$<"

.PHONY: usbimg
usbimg: $(USB_SETUP_DEPS) $(USB_DEPS) $(if $(filter 0,$(USB_PACK)),,pack)
	@for t in sgdisk mkfs.fat mmd mcopy truncate dd; do command -v $$t >/dev/null || { echo "usbimg needs $$t"; exit 1; }; done
	@set -e; \
	mkdir -p $(USB_DIR); rm -f $(USB_DIR)/part.img; \
	packdir=""; if [ "$(USB_PACK)" != "0" ] && [ -d $(BUILD)/pack ] && [ -n "$$(ls -A $(BUILD)/pack)" ]; then packdir=$(BUILD)/pack; fi; \
	log_b=$$((16 * 1048576)); kfs_b=$$(($(USB_KFS_MB) * 1048576)); \
	efi_b=$$(stat -c %s $(USB_LOADER)); emg_b=$$(stat -c %s $(USB_LOADER_EMERGENCY)); \
	kern_b=0; if [ -n "$(USB_KERNEL)" ]; then kern_b=$$(stat -c %s $(USB_KERNEL)); fi; \
	pack_b=0; if [ -n "$$packdir" ]; then pack_b=$$(du -sb $$packdir | cut -f1); fi; \
	setup_b=0; for f in $(USB_SETUP_DEPS); do setup_b=$$((setup_b + $$(stat -L -c %s $$f))); done; \
	need=$$(( 2 * efi_b + emg_b + kern_b + log_b + kfs_b + pack_b + setup_b )); \
	part_mb=$$(( need / 1048576 * 105 / 100 + 8 )); if [ $$part_mb -lt 64 ]; then part_mb=64; fi; \
	part_sectors=$$(( part_mb * 2048 )); \
	truncate -s $$(( part_mb * 1048576 )) $(USB_DIR)/part.img; \
	mkfs.fat -F 32 -n KURONO $(USB_DIR)/part.img >/dev/null; \
	truncate -s $$log_b $(USB_DIR)/KURONO.LOG; truncate -s $$kfs_b $(USB_DIR)/KURONO.KFS; \
	printf 'Kurono OS installed by the Kurono installer.\r\nPrimary loader: \\EFI\\KURONO\\KURONO.EFI\r\nFallback loader: \\EFI\\BOOT\\BOOTX64.EFI\r\nBoot log: \\KURONO.LOG\r\nPersistent store: \\KURONO.KFS\r\n' > $(USB_DIR)/README.TXT; \
	printf 'Kurono live stick: this is the live system, nothing is installed here.\r\n' > $(USB_DIR)/LIVEUSB.TXT; \
	printf 'name=Kurono OS\r\npartition=KURONO\r\nfilesystem=fat32\r\nloader=EFI/BOOT/BOOTX64.EFI\r\nlog=KURONO.LOG\r\nstore=KURONO.KFS\r\n' > $(USB_DIR)/KURONO.INST; \
	printf 'echo Kurono OS\r\nfs0:\\EFI\\BOOT\\BOOTX64.EFI\r\n' > $(USB_DIR)/STARTUP.NSH; \
	P=$(USB_DIR)/part.img; export MTOOLS_SKIP_CHECK=1; \
	mmd -i $$P ::EFI ::EFI/BOOT ::EFI/KURONO; \
	mcopy -i $$P $(USB_LOADER) ::EFI/BOOT/BOOTX64.EFI; \
	mcopy -i $$P $(USB_LOADER) ::EFI/KURONO/KURONO.EFI; \
	mcopy -i $$P $(USB_LOADER_EMERGENCY) ::EFI/KURONO/KEMERG.EFI; \
	if [ "$(USB_SETUP)" = 1 ]; then mmd -i $$P ::boot; \
	  mcopy -o -i $$P $(USB_GRUB) ::EFI/BOOT/BOOTX64.EFI; \
	  mcopy -i $$P $(EFI_APP_SETUP_FILE) ::boot/kurono_setup.efi; \
	  mcopy -i $$P $(BUILD)/boot/WALLS.PAK ::boot/WALLS.PAK; \
	  if [ -n "$(USB_CLIP)" ]; then mcopy -i $$P $(USB_CLIP) ::SETUPG.KVD; fi; \
	  mcopy -i $$P $(KERNEL_MEDIA) ::boot/kurono.elf; fi; \
	if [ -n "$(USB_KERNEL)" ]; then mcopy -i $$P $(USB_KERNEL) ::KURONO.ELF; fi; \
	mcopy -i $$P $(USB_DIR)/README.TXT ::EFI/README.TXT; \
	mcopy -i $$P $(USB_DIR)/KURONO.INST $(USB_DIR)/STARTUP.NSH $(USB_DIR)/LIVEUSB.TXT ::/; \
	mcopy -i $$P $(USB_DIR)/KURONO.LOG $(USB_DIR)/KURONO.KFS ::/; \
	python3 ../tools/kboot/mkkboot.py $(USB_DIR)/KBOOT.CFG $(USB_FIRST_FLAGS) && mcopy -i $$P $(USB_DIR)/KBOOT.CFG ::/; \
	if [ -n "$(USB_FLAGS)" ]; then printf '%s\r\n' "$(USB_FLAGS)" | mcopy -i $$P - ::KFLAGS.TXT; fi; \
	if [ -n "$$packdir" ]; then mcopy -i $$P $$packdir/* ::/; fi; \
	rm -f $(USB_DIR)/KURONO.LOG $(USB_DIR)/KURONO.KFS; \
	rm -f $(USB_IMG); truncate -s $$(( (2048 + part_sectors + 2048) * 512 )) $(USB_IMG); \
	sgdisk -o -n 1:2048:+$$part_sectors -t 1:$(USB_TYPE) -c 1:KURONO $(USB_IMG) >/dev/null; \
	dd if=$$P of=$(USB_IMG) bs=1M seek=1 conv=notrunc status=none; \
	rm -f $$P $(USB_DIR)/README.TXT $(USB_DIR)/KURONO.INST $(USB_DIR)/STARTUP.NSH $(USB_DIR)/LIVEUSB.TXT; rmdir $(USB_DIR) || true; \
	echo "  USB image: $(USB_IMG) ($$(du -h $(USB_IMG) | cut -f1))"; \
	echo "  flash: sudo dd if=$(USB_IMG) of=/dev/sdX bs=4M conv=fsync status=progress"; \
	echo "  WARNING: this erases /dev/sdX; check it with lsblk first."

# Run in QEMU (accelerated, high refresh)
run: iso
	qemu-system-x86_64 \
	    -cdrom $(ISO) \
	    -m 10G \
	    -smp 4 \
	    -accel whpx,kernel-irqchip=off \
	    -vga std \
	    -display sdl \
	    -serial stdio \
	    -device sb16 \
	    -device e1000,netdev=net0 \
	    -netdev user,id=net0,hostfwd=tcp::8080-:80 \
	    -device virtio-balloon-pci \
	    -no-reboot -no-shutdown

# Run without acceleration (fallback)
run-noaccel: all
	qemu-system-x86_64 \
	    -kernel $(KERNEL) \
	    -m 10G \
	    -smp 4 \
	    -vga std \
	    -serial stdio \
	    -device sb16 \
	    -device e1000,netdev=net0 \
	    -netdev user,id=net0,hostfwd=tcp::8080-:80 \
	    -no-reboot -no-shutdown

# Run with GPU passthrough (requires IOMMU + VFIO)
# Usage: make run-passthrough GPU_BDF=01:00.0
GPU_BDF ?= 01:00.0
run-passthrough: all
	qemu-system-x86_64 \
	    -kernel $(KERNEL) \
	    -m 10G \
	    -smp 4,sockets=1,cores=4,threads=1 \
	    -accel whpx,kernel-irqchip=off \
	    -machine type=q35,accel=whpx \
	    -vga none \
	    -device vfio-pci,host=$(GPU_BDF),multifunction=on \
	    -display sdl \
	    -serial stdio \
	    -device sb16 \
	    -device e1000,netdev=net0 \
	    -netdev user,id=net0,hostfwd=tcp::8080-:80 \
	    -device virtio-balloon-pci \
	    -no-reboot -no-shutdown

# Run with KVM on Linux host (AMD-V / VT-x)
run-kvm: all
	qemu-system-x86_64 \
	    -kernel $(KERNEL) \
	    -m 10G \
	    -cpu host \
	    -smp 4,sockets=1,cores=4,threads=1 \
	    -enable-kvm \
	    -machine type=q35 \
	    -vga std \
	    -display gtk,gl=on \
	    -serial stdio \
	    -device sb16 \
	    -device e1000,netdev=net0 \
	    -netdev user,id=net0,hostfwd=tcp::8080-:80 \
	    -device virtio-balloon-pci \
	    -no-reboot -no-shutdown

# Debug with GDB
debug: all
	qemu-system-x86_64 \
	    -kernel $(KERNEL) \
	    -m 10G \
	    -smp 4 \
	    -accel whpx,kernel-irqchip=off \
	    -vga std \
	    -serial stdio \
	    -device e1000,netdev=net0 \
	    -netdev user,id=net0,hostfwd=tcp::8080-:80 \
	    -s -S \
	    -no-reboot -no-shutdown

# Clean
clean:
	rm -rf $(BUILD)
	@echo "Build directory cleaned."

# pack: the on-demand asset files, named for the KURONO partition root (8.3).
# copy everything in ../build/pack next to FIREFOX.TAR on the stick. missing
# sources are skipped, and missing driver containers are listed.
# the driver lists for tools/release_check.sh
.PHONY: print-kld-list print-drvset-list
print-kld-list:
	@echo $(KLD_CONTAINER_LIST)
print-drvset-list:
	@echo $(DRVSET_PAIRS)

.PHONY: pack
KUI_PACK_ELFS = $(KUI_CALC_ELF) $(KUI_CLOCK_ELF) $(KUI_EDITOR_ELF) $(KUI_FILES_ELF) $(KUI_TASKMGR_ELF) $(KUI_MEDIA_ELF) $(KUI_DENJI_ELF) $(KUI_TERM_ELF) $(KUI_SETTINGS_ELF) $(KUI_INSTALLER_ELF) $(KUI_CAMERA_ELF) $(KUI_STORETEST_ELF)
STICK_FW_DEPS = $(if $(wildcard $(STICK_FW_SRC_DIR)/*.ucode),$(STICK_FW_BIN))
pack: $(WALL_FILES) $(KPY_ELF) $(KUI_PACK_ELFS) $(KCASTD_ELF) $(KCASTCLI_ELF) $(EMOJI_PAK) $(FALLBK_PAK) $(NOTOEMJ_TTF) $(STICK_FW_DEPS)
	@mkdir -p $(BUILD)/pack
	@for n in $(FAULT_PIC_NAMES); do f=$(FAULT_PIC_DIR)/F$$n.PIC; \
	  if [ -s "$$f" ]; then cp "$$f" $(BUILD)/pack/ || exit 1; continue; fi; \
	  echo "  pack: MISSING F$$n.PIC, a place of the fault screen (tools/faultscreen/make_places.sh)"; \
	  [ "$(KURONO_RELEASE)" != 1 ] || exit 1; done
	@packed=0; missing=0; \
	for pair in $(KLD_CONTAINER_LIST); do \
	  fam=$${pair%%:*}; dst=$${pair##*:}; \
	  src=$(abspath $(SRC)/../kld/build/$$fam)/kld-$$fam.elf; \
	  if [ -f "$$src" ]; then \
	    objcopy --strip-debug "$$src" $(BUILD)/pack/$$dst.tmp && \
	      chmod 755 $(BUILD)/pack/$$dst.tmp && mv -f $(BUILD)/pack/$$dst.tmp $(BUILD)/pack/$$dst && \
	      packed=$$((packed + 1)) || { echo "  pack: FAILED container $$dst"; exit 1; }; \
	  else \
	    echo "  pack: missing container $$dst ($$src not built)"; \
	    missing=$$((missing + 1)); \
	  fi; \
	done; \
	echo "  Container pack: $$packed built, $$missing missing"
	@for pair in "$(ALPINE_KERNEL_BIN):ALPKERN.BIN" "$(ALPINE_INITRD_BIN):ALPINIT.BIN" \
	  "$(RTOOLS_TAR):RTOOLS.TAR" "$(FFMPEG_ELF):FFMPEG.ELF" "$(KPY_ELF):KPYTHON.ELF" \
	  "$(KLDE1K_ELF):KLDE1K.ELF" "$(KLD8139_ELF):KLD8139.ELF" "$(KLD1000_ELF):KLD1000.ELF" "$(KLDIGB_ELF):KLDIGB.ELF" "$(wildcard ../kld/build/r8169/kld-r8169.elf):KLDR8169.ELF" "$(wildcard ../kld/build/igc/kld-igc.elf):KLDIGC.ELF" "$(KLDPCNT_ELF):KLDPCNT.ELF" "$(KLDNE2K_ELF):KLDNE2K.ELF" "$(KLDVMX_ELF):KLDVMX3.ELF" "$(KLDVIRT_ELF):KLDVIRT.ELF" "$(KLDUSB_ELF):KLDUSB.ELF" "$(KLDUSBS_ELF):KLDUSBS.ELF" "$(KLDIWL_ELF):KLDIWL.ELF" "$(KLDDCIRRUS_ELF):KLDCIR.ELF" \
	  "$(KLDBOCHS_ELF):KLDBOC.ELF" "$(KLDI915_ELF):KLDI915.ELF" "$(KLDSNDHDA_ELF):KLDHDA.ELF" "$(KLDVGPU_ELF):KLDVGPU.ELF" "$(KLDSNDUSB_ELF):KLDSNDU.ELF" "$(KLDUSBSER_ELF):KLDUSBR.ELF" "$(KLDHWSIM_ELF):KLDSIM.ELF" "$(wildcard ../kld/build/uvc/kld-uvc.elf):KLDUVC.ELF" "$(SRC)/../kld/build/btusb/kld-btusb.elf:KLDBT.ELF" "$(KLDACPI_ELF):KLDACPI.ELF" "$(KLKL_ELF):KLKL.ELF" "$(DENJI_MP4_BIN):DENJI.MP4" "$(DENJI_KVID_BIN):DENJI.KVD" \
	  "$(SSSTIK_MP4_BIN):SSSTIK.MP4" "$(SSSTIK_KVID_BIN):SSSTIK.KVD" \
	  "$(XKB_TAR_BIN):XKB.TAR" "$(FONTS_TAR_BIN):FONTS.TAR" \
	  "$(NSSLIBS_TAR_BIN):NSSLIB.TAR" "$(ICU_DAT_BIN):ICUDT.DAT" \
	  "$(PIXBUF_BIN):PIXBUF.SO" "$(PRINTRT_TAR):PRINTRT.TAR" \
	  "$(EMOJI_PAK):EMOJI.PAK" "$(FALLBK_PAK):FALLBK.PAK" "$(NOTOEMJ_TTF):NOTOEMJI.TTF" \
	  "$(KCASTD_ELF):KCASTD.ELF" "$(KPW_SO):KPW.SO" "$(KCASTCLI_ELF):KCASTCLI.ELF" \
	  "$(FFAVC_SO):FFAVC.SO" "$(FFAVU_SO):FFAVU.SO" \
	  "$(BASH_ELF):BASH.ELF" "$(GIT_ELF):GIT.ELF" "$(MUSL_LIBC_SO):MUSLLIBC.SO" \
	  "$(GITHTTP_ELF):GITHTTP.ELF" "$(CURL_ELF):CURL.ELF" "$(DEVKIT_TAR):DEVKIT.TAR" \
	  "$(KUI_CALC_ELF):KUICALC.ELF" "$(KUI_CLOCK_ELF):KUICLOCK.ELF" "$(KUI_EDITOR_ELF):KUIEDIT.ELF" \
	  "$(KUI_FILES_ELF):KUIFILE.ELF" "$(KUI_TASKMGR_ELF):KUITASK.ELF" \
	  "$(KUI_MEDIA_ELF):KUIMEDIA.ELF" "$(KUI_DENJI_ELF):KUIDENJI.ELF" \
	  "$(KUI_TERM_ELF):KUITERM.ELF" "$(KUI_SETTINGS_ELF):KUISETT.ELF" \
	  "$(KUI_INSTALLER_ELF):KUIINST.ELF" "$(KUI_CAMERA_ELF):KUICAM.ELF" "$(KUI_STORETEST_ELF):KUITEST.ELF"; do \
	  src=$${pair%%:*}; dst=$${pair##*:}; \
	  if [ -f "$$src" ]; then cmp -s "$$src" $(BUILD)/pack/$$dst || cp "$$src" $(BUILD)/pack/$$dst; fi; \
	done
	@if [ -f $(STICK_FW_BIN) ]; then cp $(STICK_FW_BIN) $(BUILD)/pack/WIFIFW.BIN; fi
	@echo "  Asset pack: $(BUILD)/pack ($$(du -sh $(BUILD)/pack | cut -f1))"

# files these objects carry inside them (.incbin, #include of text)
$(BUILD)/system/agent_tools.o: $(wildcard ../tools/devkit/*.sh) ../tools/debian-gpu/install-nvidia.sh
$(BUILD)/system/claude_host.o: $(SRC)/system/claude_skill.inc

# KURONO_DEPS=1 (kwork build): every object remembers the headers it was made from, so a changed
# header compiles what includes it and nothing else. kept last: the .d files hold targets.
ifeq ($(KURONO_DEPS),1)
CXXFLAGS += -MMD -MP
-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)
endif

# what kwork build makes beside the kernel, as file:name on the KURONO partition
KWORK_PROGRAMS = $(KUI_CALC_ELF):KUICALC.ELF $(KUI_CLOCK_ELF):KUICLOCK.ELF $(KUI_EDITOR_ELF):KUIEDIT.ELF $(KUI_FILES_ELF):KUIFILE.ELF \
    $(KUI_TASKMGR_ELF):KUITASK.ELF $(KUI_MEDIA_ELF):KUIMEDIA.ELF $(KUI_DENJI_ELF):KUIDENJI.ELF $(KUI_TERM_ELF):KUITERM.ELF \
    $(KUI_SETTINGS_ELF):KUISETT.ELF $(KUI_INSTALLER_ELF):KUIINST.ELF $(KUI_CAMERA_ELF):KUICAM.ELF $(KUI_STORETEST_ELF):KUITEST.ELF \
    $(KCASTD_ELF):KCASTD.ELF $(KCASTCLI_ELF):KCASTCLI.ELF
.PHONY: print-kwork
print-kwork:
	@echo $(KWORK_PROGRAMS)
