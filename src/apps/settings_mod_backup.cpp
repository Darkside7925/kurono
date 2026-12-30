// the backup settings page. it lists where a backup can go and what it holds, runs
// the job, and shows what a restore would do before writing. kurono.backup=0 shows only a note.
#include "system_settings.h"
#include "settings_kit.h"
#include "../system/kbackup.h"
#include "../drivers/timer.h"
#include "../drivers/graphics.h"

using namespace SettingsUI;
using namespace KBackup;

static Target   s_t[MAX_TARGETS];
static int      s_nt = 0;
static int      s_pick = 0;                    // index into the backup-capable list
static char     s_pick_dev[16];                // the picked partition, kept across rescans
static int      s_pick_part = 0;
static uint32_t s_bopt = F_BACKUP_DEFAULT;
static uint32_t s_ropt = F_RESTORE_DEFAULT;
static bool     s_confirm_erase = false;
static bool     s_confirm_restore = false;
static bool     s_scanned = false;
static char     s_names[MAX_TARGETS][72];
static const char* s_items[MAX_TARGETS];
static int      s_items_idx[MAX_TARGETS];      // s_t index behind each dropdown item
static int      s_n_items = 0;

static bool same_name(const char* a, const char* b){ while(*a && *a == *b){ a++; b++; } return *a == 0 && *b == 0; }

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

static void backup_on_show(){
    s_scanned = false;
    s_confirm_erase = s_confirm_restore = false;
    if(Enabled() && !Busy()){ char w[96]; StartScan(w, sizeof(w)); }
}

static void load_targets(){
    s_nt = Targets(s_t, MAX_TARGETS);
    s_n_items = 0;
    for(int i = 0; i < s_nt; i++){
        if(s_t[i].kind == 2) continue;
        char sz[24]; size_str(s_t[i].size_bytes, sz, 24);
        StrCpy(s_names[s_n_items], s_t[i].dev_name, 72);
        char pn[8]; IntToStr(s_t[i].part_no, pn, 8);
        StrApp(s_names[s_n_items], pn, 72);
        StrApp(s_names[s_n_items], "  ", 72);
        StrApp(s_names[s_n_items], s_t[i].label[0] ? s_t[i].label : "(no name)", 72);
        StrApp(s_names[s_n_items], ", ", 72); StrApp(s_names[s_n_items], sz, 72);
        StrApp(s_names[s_n_items], s_t[i].kind == 0 ? ", FAT32" : ", will be erased", 72);
        s_items[s_n_items] = s_names[s_n_items];
        s_items_idx[s_n_items] = i;
        if(s_pick_dev[0] && same_name(s_pick_dev, s_t[i].dev_name) && s_pick_part == s_t[i].part_no) s_pick = s_n_items;
        s_n_items++;
    }
    if(s_pick >= s_n_items) s_pick = 0;
}

static bool toggle_bit(const char* label, uint32_t* opts, uint32_t bit, const char* sub){
    bool on = (*opts & bit) != 0;
    if(Toggle(label, &on, sub)){ if(on) *opts |= bit; else *opts &= ~bit; return true; }
    return false;
}

static void job_group(const Status& st){
    if(!st.running && st.result == RES_NONE) return;
    const char* what = st.op == OP_BACKUP ? "Backup" : st.op == OP_RESTORE ? "Restore" : st.op == OP_INSPECT ? "Checking the backup" : "Looking at the disks";
    if(st.op == OP_SCAN && !st.running) return;
    if(Drawing() && st.running) Graphics::RequestFrameAt(Timer::GetRealMs() + 250);
    Group(what);
    if(st.running){
        char line[96]; StrCpy(line, st.label, 96);
        Meter(what, line, st.pct);
        if(st.total){
            char a[24], b[24], v[64]; size_str(st.done, a, 24); size_str(st.total, b, 24);
            StrCpy(v, a, 64); StrApp(v, " of ", 64); StrApp(v, b, 64);
            Info("Progress", v);
        }
        if(Button("Stop", "Stop", BTN_SECONDARY, st.op == OP_RESTORE ? "Files already restored stay restored; the file in progress is dropped and the old copy stays" : "The old backup, if there is one, stays as it was")) Cancel();
    } else {
        if(st.result == RES_OK) Info(what, "Done", st.detail[0] ? st.detail : nullptr, T().success);
        else if(st.result == RES_CANCELLED) Info(what, "Stopped", "Nothing was changed that you would miss", T().warn);
        else Info(what, "Did not finish", st.detail[0] ? st.detail : nullptr, T().danger);
        if(st.restart_needed && Button("Restart to use the restored files", "Restart", BTN_PRIMARY, "Your files are read again when Kurono starts")) RestartNow();
    }
    EndGroup();
}

static void backup_group(const Source& src, const Status& st){
    Group("Where to", "One folder, KBACKUP, on another disk or a USB stick. It is read back and checked.");
    if(s_n_items == 0){
        Info("Where to", s_scanned ? "No place was found" : "Looking");
        if(Button("Plug in a USB stick or another disk", "Look again", BTN_SECONDARY, nullptr) && !st.running){ char w[96]; StartScan(w, sizeof(w)); }
        EndGroup();
        return;
    }
    if(Dropdown("Disk", s_items, s_n_items, &s_pick, nullptr)){
        s_confirm_erase = false;
        const Target& t = s_t[s_items_idx[s_pick]];
        StrCpy(s_pick_dev, t.dev_name, 16); s_pick_part = t.part_no;
    }
    const Target& t = s_t[s_items_idx[s_pick]];
    char b[96], a[24];
    if(t.kind == 0){
        size_str(t.free_bytes, a, 24); StrCpy(b, a, 96); StrApp(b, " free", 96);
        Info("Space there", b);
        if(t.has_backup) Info("Backup there now", t.backup_when, "Replaced once the new one is finished");
    } else {
        Info("This partition", "Cannot hold a backup as it is", "Kurono can erase it and make it FAT32", T().warn);
    }
    EndGroup();

    Group("What goes in");
    char sz[24], sub[96];
    Info("Your files and settings", "Always");
    if(src.guest_bytes || src.guest_on_partition[0] || src.guest_on_partition[1]){
        size_str(src.guest_bytes, sz, 24); StrCpy(sub, sz, 96); StrApp(sub, " on this disk", 96);
        if(src.guest_on_partition[0] || src.guest_on_partition[1]) StrApp(sub, ", not one on its own partition", 96);
        toggle_bit("Linux disks", &s_bopt, F_GUESTS, sub);
    }
    if(src.media_bytes){ size_str(src.media_bytes, sz, 24); toggle_bit("Wallpapers and videos", &s_bopt, F_MEDIA, sz); }
    if(src.log_bytes){ size_str(src.log_bytes, sz, 24); toggle_bit("Old logs", &s_bopt, F_LOGS, sz); }
    if(src.login_bytes) toggle_bit("Saved logins (Claude, OpenCode)", &s_bopt, F_LOGINS, "Whoever has the backup can use them");
    uint64_t total = src.data_bytes + src.config_bytes;
    if(s_bopt & F_GUESTS) total += src.guest_bytes;
    if(s_bopt & F_MEDIA) total += src.media_bytes;
    if(s_bopt & F_LOGS) total += src.log_bytes;
    if(s_bopt & F_LOGINS) total += src.login_bytes;
    size_str(total, sz, 24);
    StrCpy(b, "Up to ", 96); StrApp(b, sz, 96);
    char pk[24]; size_str(src.pack_bytes, pk, 24);
    StrCpy(sub, "Without the programs of Kurono, ", 96); StrApp(sub, pk, 96);
    Info("Size", b, sub);
    EndGroup();

    Group("Start");
    if(t.has_backup && t.kind == 0 && t.free_bytes < total)
        toggle_bit("Remove the old backup first", &s_bopt, F_REPLACE_OLD, "There is not room for two backups on this partition");
    if(t.has_backup)
        toggle_bit("Replace the old backup with a smaller one", &s_bopt, F_REPLACE_SHORTER, "Otherwise a backup with fewer files or bytes is refused");
    if(st.running){
        Info("Back up", "Something else is running");
    } else if(t.kind == 1){
        if(!s_confirm_erase){
            if(Button("Everything on it is lost", "Erase and back up", BTN_DESTRUCTIVE)) s_confirm_erase = true;
        } else {
            StrCpy(b, "Erase ", 96); StrApp(b, t.dev_name, 96); char pn[8]; IntToStr(t.part_no, pn, 8); StrApp(b, pn, 96);
            StrApp(b, " (", 96); size_str(t.size_bytes, a, 24); StrApp(b, a, 96); StrApp(b, ")", 96);
            if(Button(b, "Erase and back up", BTN_DESTRUCTIVE, "Its files cannot be brought back")){
                char w[96]; StartBackup(s_items_idx[s_pick], s_bopt | F_FORMAT, w, sizeof(w));
                s_confirm_erase = false;
            }
            if(Button("Leave it alone", "Cancel", BTN_SECONDARY, nullptr)) s_confirm_erase = false;
        }
    } else {
        if(Button("Everything chosen above", "Back up now", BTN_PRIMARY)){
            char w[96]; StartBackup(s_items_idx[s_pick], s_bopt, w, sizeof(w));
        }
    }
    EndGroup();
}

static void plan_notes(const Plan& p){
    for(int i = 0; i < p.n_lines; i++){
        char line[140];
        const char* pre = p.lines[i].sev == 3 ? "Cannot restore: " : p.lines[i].sev == 2 ? "Careful: " : "";
        StrCpy(line, pre, 140); StrApp(line, p.lines[i].text, 140);
        Note(line);
    }
}

static void restore_group(const Status& st){
    Group("Restore", "Opening a backup changes nothing.");
    int found = 0;
    for(int i = 0; i < s_nt; i++){
        if(!s_t[i].has_backup) continue;
        found++;
        PushId(i);
        char title[72], sub[96], sz[24];
        StrCpy(title, s_t[i].dev_name, 72); char pn[8]; IntToStr(s_t[i].part_no, pn, 8); StrApp(title, pn, 72);
        StrApp(title, "  ", 72); StrApp(title, s_t[i].label[0] ? s_t[i].label : "(no name)", 72);
        size_str(s_t[i].backup_bytes, sz, 24);
        StrCpy(sub, "Made ", 96); StrApp(sub, s_t[i].backup_when, 96); StrApp(sub, ", ", 96); StrApp(sub, sz, 96);
        if(!st.running && Button(title, "Open", BTN_SECONDARY, sub)){
            char w[96]; StartInspect(i, w, sizeof(w)); s_confirm_restore = false;
        } else if(st.running) Info(title, "Busy", sub);
        PopId();
    }
    if(!found) Info("Backups", s_scanned ? "None was found" : "Looking");
    if(!st.running && Button("Plug in the disk that has one", "Look again", BTN_SECONDARY, nullptr)){ char w[96]; StartScan(w, sizeof(w)); }
    EndGroup();
}

static void backup_build(){
    if(!Enabled()){
        Group("Backup");
        Info("Backup", "Off", "Turned off for this start (kurono.backup=0)");
        EndGroup();
        return;
    }
    load_targets();
    if(s_nt > 0 || Busy()) s_scanned = true;
    Status st; GetStatus(&st);
    if(st.op == OP_SCAN && !st.running && s_nt >= 0) s_scanned = true;
    Source src; GetSource(&src);
    job_group(st);
    if(!src.valid){ Group("Back up Kurono"); Info("Reading this install", "Please wait", nullptr); EndGroup(); }
    else backup_group(src, st);
    restore_group(st);

    if(SKit::C.pass == SKit::P_SEARCH) return;      // looking for a word must not ask the system for a plan
    // the plan of the backup that was opened last
    Plan plan; GetPlan(s_ropt, &plan);
    if(plan.valid && !(st.running && st.op == OP_INSPECT)){
        Group("What a restore would do");
        char hd[96]; StrCpy(hd, plan.created[0] ? plan.created : "unknown", 96);
        Info("Backup made", hd);
        { char n[24]; IntToStr((int)plan.n_ok, n, 24); StrCpy(hd, n, 96); StrApp(hd, " files good", 96);
          if(plan.n_bad){ IntToStr((int)plan.n_bad, n, 24); StrApp(hd, ", ", 96); StrApp(hd, n, 96); StrApp(hd, " damaged", 96); }
          Info("Check", hd, nullptr, plan.n_bad ? T().warn : T().success); }
        EndGroup();
        plan_notes(plan);
        Group("Restore these");
        char sz[24];
        if(plan.has_guests){ size_str(plan.guest_bytes, sz, 24); toggle_bit("Linux disks", &s_ropt, F_GUESTS, sz); }
        if(plan.has_media){ size_str(plan.media_bytes, sz, 24); toggle_bit("Wallpapers and videos", &s_ropt, F_MEDIA, sz); }
        if(plan.has_logins) toggle_bit("Saved logins", &s_ropt, F_LOGINS, "Claude and OpenCode sign-ins");
        if(plan.has_logs) toggle_bit("Old logs", &s_ropt, F_LOGS, "Only logs this install does not have");
        if(plan.n_newer_local) toggle_bit("Keep files that are newer here", &s_ropt, F_KEEP_NEWER, "Otherwise the backup's copy wins");
        if(plan.n_files) toggle_bit("Replace a Linux that has its own partition", &s_ropt, F_GUEST_OVER_PART, "Off: the partition stays and the backup's disk is left out");
        toggle_bit("Write over old copies when there is no room", &s_ropt, F_INPLACE, "Less safe: a power cut can leave a file half written. The backup stays intact");
        EndGroup();
        Group("Bring it back");
        if(st.running) Info("Restore", "Something else is running");
        else if(!plan.can_restore && !plan.blocked) Info("Restore", "Nothing to restore", "This install already has everything in the backup that these choices cover");
        else if(!plan.can_restore) Info("Restore", "Not possible yet", "See the lines above", T().danger);
        else if(!s_confirm_restore){
            if(Button("Restore", "Restore...", BTN_DESTRUCTIVE, "Shows one last question")) s_confirm_restore = true;
        } else {
            char b[96], n[24]; size_str(plan.write_bytes, sz, 24);
            IntToStr((int)(plan.n_new + plan.n_replace), n, 24);
            StrCpy(b, "Write ", 96); StrApp(b, n, 96); StrApp(b, " files (", 96); StrApp(b, sz, 96); StrApp(b, ")", 96);
            if(Button(b, "Restore now", BTN_DESTRUCTIVE, "Each file is checked before it takes the old one's place")){
                char w[96]; StartRestore(s_ropt, w, sizeof(w)); s_confirm_restore = false;
            }
            if(Button("Not now", "Cancel", BTN_SECONDARY, nullptr)) s_confirm_restore = false;
        }
        EndGroup();
    }
}

extern const SettingsModule g_backup_module = {
    "backup", "Backup", "", backup_on_show, nullptr, nullptr, nullptr, backup_build
};
// end of file.
