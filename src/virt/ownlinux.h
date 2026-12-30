#pragma once
#include <stdint.h>

struct LinuxGuestSpec;

namespace OwnLinux {
    enum State {
        ST_OK = 0,
        ST_DIRTY,           // ext4 needs recovery / not cleanly unmounted
        ST_HIBERNATED,      // a resume image in its swap
        ST_FSERR,           // ext4 says it has errors
        ST_NOKERNEL,        // no bootable kernel with modules found
        ST_NOVIRTIO,        // its kernel has no virtio disk driver
        ST_UNSUPPORTED,     // not ext4, separate /usr, ...
        ST_IOERR,
    };
    struct Found {
        int      partno;            // gpt entry number (nvme0n1p<partno>)
        char     partuuid[40];
        uint8_t  guid_raw[16];
        uint64_t lba, lbas;         // device lbas
        char     fstype[12];        // "ext4", "btrfs" ...
        char     fsuuid[40];
        char     label[20];
        char     name[64];          // PRETTY_NAME
        char     id[24];            // os-release ID
        char     kver[64];          // the kernel kurono boots
        char     kpath[128];        // its path in the root
        int      nkernels;
        bool     systemd, bedrock;
        char     bedrock_init[64];  // bedrock.conf [init] default
        char     init_arg[80];      // init= from the install's grub entry
        char     home[96];          // a separate /home in fstab ("" = on the root)
        int      hib_part;          // swap partition with the saved session, 0: a file or unknown
        char     other_mount[64];   // /boot, /var or /home on another partition: no writing to the system itself
        bool     sep_boot;          // /boot is its own mount (a non-efi boot partition)
        char     left_out[160];     // data mounts left out of the guest
        bool     mods_builtin;      // virtio_blk and ext4 built into the kernel
        bool     dirty;             // its ext4 needs journal recovery / was not shut down cleanly
        bool     hibernated;        // a saved session is in its swap
        bool     stale_overlay;     // set when the overlay does not match the disk any more.
        bool     has_efi;           // fstab mounts an EFI directory (/boot/efi, /efi, /boot vfat)
        bool     efi_matched;       // the real EFI partition behind that mount was found
        int      efi_partno;        // its gpt entry number, 0 = none
        uint64_t efi_lba, efi_lbas; // the real EFI partition (read only)
        uint8_t  efi_guid_raw[16];
        char     efi_dir[32];       // the guest mount point, e.g. /boot/efi
        char     efi_spec[96];      // what fstab names as its source
        char     efi_why[96];       // why no matching EFI partition was found
        uint64_t used_bytes, size_bytes;
        int      state;
        char     why[200];
    };

    void SetEnabled(bool on);              // kurono.ownlinux=0
    bool Enabled();
    void SetPartOverride(const char* v);   // kurono.ownlinux.part=
    void SetKernelOverride(const char* v); // kurono.ownlinux.kernel=
    void SetWriteTest(bool on);            // kurono.ownlinux.writetest=1

    // the quick boot pass: gpt + superblocks only, protects every linux partition
    // found (NVMe::SetProtectRange). call after DiskLog::Init.
    void BootScan();
    // the full scan (files inside each root). cached; force reads again. count
    int  Scan(bool force);
    int  Count();
    bool Get(int i, Found* out);
    // the one "My Linux" uses: linux.own.part (a partuuid) or kurono.ownlinux.part,
    // else the first that can start, else the first found. -1 none
    int  Chosen();
    bool ChoosePart(const char* partuuid);          // settings
    // write-through for the next start: the setting or the test flag
    bool WriteThrough();
    bool WriteTestFlag();

    // vm_host prepare(): everything for the guest. sp's kernel / initrd stay valid
    // until AfterLoad(). false: err says why (shown in settings).
    bool Prepare(LinuxGuestSpec* sp, int ncpu, bool debug, char* err, int cap);
    void AfterLoad();                      // the buffers went into guest ram: free them
    void Teardown();                       // vm gone: overlay closed, partition protected again
    bool Running();                        // a My Linux guest holds the partition now
    bool RunningWrite();                   // ... and writes to the installed partition
    bool FilesMayWrite(uint64_t lba, const char** why);   // Files may mount it read-write
    bool IsChosenLba(uint64_t lba);        // lba is the chosen install's partition
    const char* Note();                    // the last start's notice ("" none)
    // a bootloader tool is skipped inside the guest (it stays inside Kurono, not on the EFI).
    // the next-start confirmations are set here. repair: the guest checks its disk before
    // mounting it (tools/ownlinux/init), and in write mode only after a yes.
    enum { CONF_REPAIR = 1, CONF_HIBERNATE = 2, CONF_FRESH = 3 };
    void SetConfirm(int what, bool on);
    bool Confirm(int what);
    void StartWith(int what);              // confirm and start My Linux (settings buttons)
    bool HasOldOverlay();                  // an overlay was set aside by "start with the present state"
    int  DeleteOldOverlay(char* msg, int cap);
    bool EfiInUse();                       // an EFI overlay exists for the chosen install
    // undo the blocks saved before the last journal repair (0 ok)
    const char* ActionMsg();               // the last of those actions' result

    // the overlay of the chosen partition: bytes in use, whether one exists. no disk
    // i/o: the live overlay or what Poll last read
    bool OverlayInfo(uint64_t* bytes, uint32_t* chunks);
    // settings: ask the host thread to drop the overlay (refused while it runs)
    int  DiscardOverlay(char* msg, int cap);
    int  DiscardOverlayNow(char* msg, int cap);   // the shell: right here
    const char* DiscardMsg();                     // the last discard's result
    void RequestRescan();                         // "Look again"
    // the vm host thread, every pass while no guest runs: the first scan, rescans,
    // discards, the overlay size for settings. all disk reading happens here
    void Poll();
    void StartWorker();   // the "ownlinux" kernel process that runs Poll
    int  Report(char* out, int max);          // `vm mylinux` text

    // the Store (store/store_installed.cpp): a read-only look at the installed apps of install
    // idx, with no boot. calls cb once per /usr/share/applications/*.desktop (kind 0), per
    // /usr/share/metainfo/*.xml (kind 1) and for the package database in blocks that end on a
    // blank line (kind 2 = alpine lib/apk/db/installed, 3 = debian var/lib/dpkg/status). text is
    // NUL ended and valid only during the call. Same reader, same bounds, never a write. Returns
    // the number of callbacks, or -1 with why set (a dirty / hibernated / not ext4 install, or a
    // write-through guest holding the partition, are refused). May block for seconds: worker only.
    typedef void (*AppScanCb)(void* ctx, int kind, const char* name, const char* text, uint32_t len);
    int  ScanApps(int idx, AppScanCb cb, void* ctx, char* why, int cap);
}

// end of file.
