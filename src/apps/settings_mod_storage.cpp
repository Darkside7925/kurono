//  kurono os - settings module: storage
//  memory use (physical ram + kernel heap) as animated meters, every disk in
//  the block device registry (nvme, sata, ...), and the kurono file system with
//  its persistence state; values are sampled when the page opens. the one switch
//  is the disk write guard (drivers/diskguard.h).
#include "system_settings.h"
#include "settings_kit.h"
#include "settings_mod_storage.h"
#include "../drivers/blockdev.h"
#include "../fs/kvfs.h"
#include "../fs/persist.h"
#include "../drivers/diskguard.h"   // the disk write guard switch
#include "../drivers/timer.h"
#include "../kernel/heap.h"
#include "../kernel/pmm.h"
#include "../system/kbackup.h"
#include "../system/recovery_restart.h"
#if !defined(KUI_BACKEND_WAYLAND)
#include "../linux/ext4.h"
#include "../fs/datafs.h"
#include "../drivers/disklog.h"
#include "../security/admin.h"
#include "../system/power.h"
#include "../virt/vm_host.h"
#endif
#if defined(KUI_BACKEND_WAYLAND)
#include "../kui/ring3/kui_r3_settings.h"
#endif

#if !defined(KUI_BACKEND_WAYLAND)
// The one place that reads the ext4 data volume's numbers: DataFs::Active() says
// the volume serves the persistent tree, Ext4Vol::StatFs gives total/free,
// Ext4Vol::Flags() the journal and IsReadOnly() the state.
bool storage_info_data(uint64_t* total, uint64_t* free, bool* journal, bool* ro){
    if(total) *total = 0;
    if(free) *free = 0;
    if(journal) *journal = false;
    if(ro) *ro = false;
    if(!DataFs::Active()) return false;
    uint64_t blocks = 0, bfree = 0, files = 0, ffree = 0;
    uint32_t bsize = 0;
    Ext4Vol* v = DataFs::Volume();
    if(v){
        if(v->StatFs(&blocks, &bfree, &files, &ffree, &bsize) != 0) return false;
        if(journal) *journal = (v->Flags() & E4V_JOURNAL) != 0;
        if(ro) *ro = v->IsReadOnly();
    } else {
        if(Ext4::StatFs(&blocks, &bfree, &files, &ffree, &bsize) != 0) return false;
        if(ro) *ro = Ext4::IsReadOnly();
    }
    if(total) *total = blocks * (uint64_t)bsize;
    if(free) *free = bfree * (uint64_t)bsize;
    return true;
}

bool storage_move_offer(uint64_t* bytes, uint64_t* need){ return DataFs::MoveOffer(bytes, need); }
bool storage_move_start(){
    if(!AdminGate::Authorize("system settings", "move your files to a data partition (ext4) and restart")) return false;
    if(!DataFs::MoveRequest()) return false;
    PowerManager::Request(PowerManager::ACTION_RESTART, "settings: move to the data volume");
    return true;
}

uint64_t storage_grow_offer(uint64_t* now){ return DataFs::GrowOffer(now); }
bool storage_grow_start(uint32_t mb){
    if(!AdminGate::Authorize("system settings", "make the partition with your files bigger and restart")) return false;
    if(!DataFs::GrowRequest(mb)) return false;
    PowerManager::Request(PowerManager::ACTION_RESTART, "settings: more room for the files");
    return true;
}

bool storage_store(uint64_t* used, uint64_t* total, uint32_t* ago_s, char* why, int cap, uint64_t* can){
    // CanCreate reads the whole fat: only when nothing can be saved, once in 30 s
    static uint64_t s_can = 0; static uint32_t s_can_ms = 0;
    bool ok = PersistStore::Where(used, total, ago_s, why, cap);
    uint32_t now = Timer::GetRealMs();
    if(!ok && (!s_can_ms || now - s_can_ms > 30000u)){ s_can = PersistStore::CanCreate(); s_can_ms = now | 1u; }
    if(can) *can = ok ? 0 : s_can;
    return ok;
}
bool storage_store_make(){
    if(!AdminGate::Authorize("system settings", "make the file KURONO.KFS on the KURONO partition")) return false;
    if(!PersistStore::CreateStore()) return false;
    PowerManager::RequestSaveSoon();
    return true;
}

bool storage_info_boot(uint64_t* total, uint64_t* free){
    if(total) *total = 0;
    if(free) *free = 0;
    uint64_t lo = 0, end = 0;
    if(!DiskLog::PartitionRange(&lo, &end) || end <= lo) return false;
    uint64_t ss = DiskLog::LbaSize();
    if(!ss) ss = 512;
    if(total) *total = (end - lo) * ss;
    // RootSpace reads the whole fat from disk, 160 ms on a big partition: once in 10 s is enough
    static uint64_t s_free = 0; static uint32_t s_free_ms = 0;
    uint32_t now = Timer::GetRealMs();
    if(!s_free_ms || now - s_free_ms > 10000u){
        uint64_t fb = 0, run = 0;
        if(DiskLog::RootSpace(&fb, &run)){ s_free = fb; s_free_ms = now | 1u; }
    }
    if(free) *free = s_free;
    return true;
}

int storage_info_guest_disks(StorageGuestDisk* out, int max){
    if(!out || max <= 0) return 0;
    int n = 0;
    int cnt = VMHost::DistroCount();
    for(int i = 0; i < cnt && n < max; i++){
        const VMHost::DistroDesc* d = VMHost::GetDistro(i);
        if(!d || !d->image83 || !d->image83[0]) continue;
        uint64_t bytes = 0;
        if(DiskLog::GuestImage(d->image83, nullptr, &bytes) != 0) continue;
        StorageGuestDisk* g = &out[n++];
        int k = 0;
        if(d->name) while(d->name[k] && k < (int)sizeof(g->name) - 1){ g->name[k] = d->name[k]; k++; }
        g->name[k] = 0;
        g->bytes = bytes;
        g->partition = DiskLog::GuestIsPartition(d->image83);
    }
    return n;
}
#endif

using namespace SettingsUI;

static uint64_t s_ram_used = 0, s_ram_total = 0;
static uint64_t s_heap_used = 0, s_heap_total = 0;
static uint32_t s_fs_used = 0;
static int      s_nodes = 0;
static bool     s_persist = false;
static uint64_t s_kept_used = 0, s_kept_total = 0, s_kept_can = 0;
static uint32_t s_kept_ago = 0;
static char     s_kept_why[160], s_kept_msg[64];
static bool     s_guard = false;
static int      s_guard_lock = -1;
static char     s_guard_msg[72];
static uint32_t s_guard_t = 0;   // when the last switch call returned

static bool     s_data = false;
static uint64_t s_grow = 0, s_grow_now = 0; static int s_grow_how = 0, s_grow_gb = 0; static bool s_grow_no = false;
static bool s_move = false; static uint64_t s_move_bytes = 0; static char s_move_msg[48];
static uint64_t s_data_total = 0, s_data_free = 0;
static bool     s_data_journal = false, s_data_ro = false;
static bool     s_boot_have = false;
static uint64_t s_boot_total = 0, s_boot_free = 0;
static StorageGuestDisk s_guests[4];
static int      s_guest_count = 0;

static int count_nodes(KVFSNode* n, int depth){
    if(!n || depth > 64) return 0;
    int t = 1;
    for(int i = 0; i < n->child_count; i++) t += count_nodes(n->children[i], depth + 1);
    return t;
}

static void size_str(uint64_t bytes, char* b, int mx){
    uint64_t kb = bytes / 1024, mb = kb / 1024, gb = mb / 1024;
    if(gb >= 10){ IntToStr((int)gb, b, mx); StrApp(b, " GB", mx); return; }
    if(gb >= 1){
        IntToStr((int)gb, b, mx); StrApp(b, ".", mx);
        char f[4]; IntToStr((int)((mb % 1024) * 10 / 1024), f, 4); StrApp(b, f, mx);
        StrApp(b, " GB", mx); return;
    }
    if(mb >= 1){ IntToStr((int)mb, b, mx); StrApp(b, " MB", mx); return; }
    IntToStr((int)kb, b, mx); StrApp(b, " KB", mx);
}
static int pct(uint64_t u, uint64_t t){ return t ? (int)((u * 100) / t) : 0; }

static void storage_on_show(){
    s_ram_total = PMM::GetTotalMemory();
    s_ram_used  = PMM::GetUsedFrames() * PAGE_SIZE;
    s_heap_used = KernelHeap::GetUsed();
    s_heap_total = KernelHeap::GetTotal();
    if(!s_heap_total) s_heap_total = s_heap_used + KernelHeap::GetFree();
    s_fs_used = KVFS::DiskUsage("/");
#if defined(KUI_BACKEND_WAYLAND)
    s_nodes = SettingsBridge::NodeCount();
#else
    s_nodes = count_nodes(KVFS::GetRoot(), 0);
#endif
    s_persist = storage_store(&s_kept_used, &s_kept_total, &s_kept_ago, s_kept_why, sizeof(s_kept_why), &s_kept_can);
    s_guard = DiskGuard::On();
    s_guard_lock = DiskGuard::BootLock();
    s_guard_msg[0] = 0;
    s_move = storage_move_offer(&s_move_bytes, nullptr);
    s_data = storage_info_data(&s_data_total, &s_data_free, &s_data_journal, &s_data_ro);
    s_grow = s_data && !s_data_ro ? storage_grow_offer(&s_grow_now) : 0;
    s_grow_no = false;
    s_boot_have = s_data ? storage_info_boot(&s_boot_total, &s_boot_free) : false;
    s_guest_count = s_data ? storage_info_guest_disks(s_guests, 4) : 0;
}

static void used_of(uint64_t u, uint64_t t, char* b, int mx){
    char x[24]; size_str(u, b, mx); StrApp(b, " of ", mx); size_str(t, x, 24); StrApp(b, x, mx);
}

// where everything is, as one bar: what is used and what is free, in the room your files have
static void disk_bar(uint64_t used, uint64_t total, const char* where){
    Rect r = Wide(120);
    if(!r.w || !Drawing()) return;
    const Theme& t = T();
    char a[32], b[48];
    size_str(total > used ? total - used : 0, a, 32);
    const int face = SKit::L().title_face >= 3 ? SKit::L().title_face : 1, p = pct(used, total);
    const uint32_t c = p >= 90 ? t.danger : t.accent;
    SKit::TextIn(r.x, r.y + 2, 40.0f, a, p >= 90 ? t.danger : t.text, face);
    const int w = SKit::TextW(40.0f, a, face);
    Text(r.x + w + 12, r.y + 25, 15.0f, "free", t.text2);
    size_str(total, a, 32); StrCpy(b, a, 48); StrApp(b, " in all", 48);
    Text(r.x + r.w - TextWidth(14.0f, b), r.y + 26, 14.0f, b, t.text2);
    float f = Spring(0x5709A6E1u, (float)used / (float)(total ? total : 1), 2);
    Bar(r.x, r.y + 62, r.w, 22, f < 0 ? 0 : (f > 1 ? 1 : f), c);
    size_str(used, a, 32); StrCpy(b, a, 48); StrApp(b, " used", 48);
    Text(r.x, r.y + 96, 12.5f, b, t.text2);
    Text(r.x + r.w - TextWidth(12.5f, where), r.y + 96, 12.5f, where, t.text2);
}

static void storage_build(){
    char buf[96];
    if(s_data) disk_bar(s_data_total > s_data_free ? s_data_total - s_data_free : 0, s_data_total, "KURONO-DATA, ext4");
    else if(s_persist) disk_bar(s_kept_used, s_kept_total, "KURONO.KFS on the KURONO partition");

    // one line: where the files are, how much of it is used, or why nothing is kept
    Group("Your files");
    if(!s_data){
        if(s_persist){
            if(s_kept_ago != 0xFFFFFFFFu){
                if(s_kept_ago < 60) StrCpy(buf, "Less than a minute ago", 96);
                else { IntToStr((int)(s_kept_ago / 60), buf, 96); StrApp(buf, " min ago", 96); }
                Info("Saved", buf, nullptr, T().success);
            }
            if(s_kept_why[0]) Info("Not saved", "Not everything fits", s_kept_why, T().warn);
            // an install without a data partition can move to one, never unasked
            if(s_move){
                char sub[120];
                StrCpy(sub, "A partition of its own in the free space, ", 120); size_str(s_move_bytes, buf, 96); StrApp(sub, buf, 120);
                StrApp(sub, ". The copy here stays", 120);
                if(Button("Give your files more room", "Move and restart", BTN_SECONDARY, sub) && !storage_move_start()) StrCpy(s_move_msg, "Nothing was changed", 48);
                if(s_move_msg[0]) Info("Move", s_move_msg);
            }
        } else {
            Info("Files and settings", "Lost when you turn it off", s_kept_why, T().warn);
            if(s_kept_can){
                StrCpy(s_kept_msg, "Makes a place of ", 64); size_str(s_kept_can, buf, 96); StrApp(s_kept_msg, buf, 64);
                if(Button("Keep my files", "Make room", BTN_PRIMARY, s_kept_msg)) {
                    if(storage_store_make()){ s_persist = true; s_kept_total = s_kept_can; s_kept_used = 0; s_kept_ago = 0; s_kept_why[0] = 0; }
                }
            }
        }
        IntToStr(s_nodes, buf, 96);
        Info("Files and folders", buf);
    } else {
        if(s_data_ro) Info("State", "Read only", "Changes are not saved. The disk needs a repair", T().warn);
        else Info("State", s_data_journal ? "Good, with a journal" : "Good, without a journal", nullptr, T().success);
        if(s_grow){   // KURONO holds room it does not need
            static const char* const kHow[2] = { "Automatic", "Choose" };
            const int most = (int)(s_grow >> 30);
            char sub[120];
            size_str(s_grow_now, buf, 96); StrCpy(sub, "They have ", 120); StrApp(sub, buf, 120);
            size_str(s_grow, buf, 96); StrApp(sub, ". Up to ", 120); StrApp(sub, buf, 120); StrApp(sub, " can be used", 120);
            Segmented("Room for your files", kHow, 2, &s_grow_how, sub);
            if(s_grow_how == 1){
                if(s_grow_gb < 1 || s_grow_gb > most) s_grow_gb = most;
                IntToStr(s_grow_gb, buf, 96); StrApp(buf, " GB", 96);
                Slider("Size", &s_grow_gb, 1, most, 1, buf);
            }
            if(Button("Give your files more room", "Make room and restart", BTN_PRIMARY, "Your files are kept. It takes a minute, do not turn it off"))
                s_grow_no = !storage_grow_start(s_grow_how == 1 ? (uint32_t)s_grow_gb * 1024u : 0u);
            if(s_grow_no) Info("More room", "Nothing was changed");
        }
        if(Button("Check it", "Restart into Recovery", BTN_SECONDARY, "Nothing is changed unless you say so there")) RecoveryRestart();
    }
    if(KBackup::Enabled() && Nav("Back up and restore")) GoTo("backup");
    EndGroup();

    if(s_data){
        Group("Start partition", "KURONO, FAT32. It holds what is needed before your files are there.");
        if(s_boot_have && s_boot_total > 0){
            uint64_t bused = s_boot_total > s_boot_free ? s_boot_total - s_boot_free : 0;
            used_of(bused, s_boot_total, buf, 96);
            Meter("Used", buf, pct(bused, s_boot_total));
        } else Info("KURONO", "Not found", nullptr, T().warn);
        for(int i = 0; i < s_guest_count; i++){
            size_str(s_guests[i].bytes, buf, 96);
            StrApp(buf, s_guests[i].partition ? ", its own partition" : ", a file in it", 96);
            Info(s_guests[i].name, buf);
        }
        EndGroup();
    }

    Group("Disks");
    int n = BlockDev::Count();
    int shown = 0;
    for(int i = 0; i < n; i++){
        BlockDevice* d = BlockDev::Get(i);
        if(!d || !d->present) continue;
        PushId(i);
        size_str(d->capacity_lba * (uint64_t)(d->sector_size ? d->sector_size : 512), buf, 96);
        StrApp(buf, d->driver[0] == 'n' ? ", NVMe" : (d->driver[0] == 'a' ? ", SATA" : ", USB"), 96);
        Info(d->model[0] ? d->model : d->name, buf);
        PopId();
        shown++;
    }
    if(!shown) Info("Disks", "None, Kurono runs from memory");
    EndGroup();

    // the disk write guard (drivers/diskguard.h): off by default, an extra lock
    // on top of the protection that is always there.
    Group("Other systems", "Kurono never writes to the partitions of Windows or another Linux.");
    {
        int others = DiskGuard::OtherPartitions();
        if(others < 0) Info("Their partitions", "Not protected", "The boot option kurono.foreignwrite=1 says so", T().warn);
        else if(others > 0){ IntToStr(others, buf, 96); StrApp(buf, others == 1 ? " partition, protected" : " partitions, protected", 96); Info("Their partitions", buf, nullptr, T().success); }
        if(s_guard_lock == 1) Info("Disk lock", "On", "Set by the boot option kurono.diskguard=1", T().warn);
        else if(s_guard_lock == 0) Info("Disk lock", "Off", "Set by the boot option kurono.diskguard=0", T().warn);
        else {
            bool want = s_guard;
            bool fired = Toggle("Lock everything but Kurono's own files", &want, s_guard ? "Installing and changing partitions are blocked too" : nullptr);
            // the Enter that approves the administrator prompt reaches the focused
            // switch too and flipped it straight back on: ignore it for a moment
            // after a change went through
            if(fired && s_guard_t && Timer::GetRealMs() - s_guard_t < 1500u) fired = false;
            if(fired){
                bool ok = DiskGuard::SetEnabled(want);
                s_guard_t = Timer::GetRealMs();
                if(!s_guard_t) s_guard_t = 1;
                if(ok){
                    s_guard = want;
                    StrCpy(s_guard_msg, want ? "On, also after a restart" : "Off", 72);
                } else StrCpy(s_guard_msg, want ? "It could not be turned on" : "Only an administrator can turn it off", 72);
            }
        }
        uint64_t refused = DiskGuard::Refused();
        if(refused){
            IntToStr((int)(refused > 999999 ? 999999 : refused), buf, 96);
            Info("Writes stopped since the start", buf);
        }
        if(s_guard_msg[0]) Info("Disk lock", s_guard_msg);
    }
    EndGroup();
}

extern const SettingsModule g_storage_module = {
    "storage", "Storage", "", storage_on_show, nullptr, nullptr, nullptr, storage_build
};
// end of file.
