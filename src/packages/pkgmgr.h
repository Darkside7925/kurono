#pragma once
//  kurono os - package manager (kpkg)

#define PKG_MAX_PACKAGES  64
#define PKG_MAX_NAME      32
#define PKG_MAX_DESC      64
#define PKG_MAX_DEPS       8

enum PkgState {
    PKG_AVAILABLE = 0,
    PKG_INSTALLED = 1,
    PKG_UPDATING  = 2,
    PKG_BROKEN    = 3
};

struct Package {
    char name[PKG_MAX_NAME];
    char version[16];
    char latest_version[16];
    char description[PKG_MAX_DESC];
    char category[16];
    char repo_path[64];          // legacy: relative tarball path
    char manifest_url[160];      // /packages/<name>/manifest.json
    char download_url[160];      // path returned in manifest "url"
    char sha256[72];             // hex sha256 from manifest
    PkgState state;
    unsigned int size;           // kb
    char deps[PKG_MAX_DEPS][PKG_MAX_NAME];
    int  dep_count;
    // repository format v3 (signed index, see kpkg_repo.h).
    unsigned long long size_bytes;   // payload size on the server
    char license[32];
    char source[96];                 // where the source of a GPL package lives
    unsigned char v3;                // listed by the signed index
    unsigned char builtin;           // already part of this system, not installed by kpkg
};

class PackageManager {
public:
    static void Init();

    static bool Install(const char* name);
    static bool InstallForce(const char* name, bool force);   // force: replace a built in copy / reinstall
    static bool RemoveForce(const char* name, bool force);
    static bool InstallKro(const char* path, char* app_name_out, int app_name_max,
                           char* entry_path_out, int entry_path_max);
    static bool Remove(const char* name);
    static bool Update(const char* name);
    static bool UpdateAll();

    // claude code straight from anthropic's release storage over https (kfetch),
    // sha256-verified against the release manifest, kept in /opt/claude and
    // persisted. channel is latest, stable or X.Y.Z; only_if_newer is `update`.
    static bool InstallClaude(const char* channel, bool only_if_newer);
    static bool RemoveClaude();
    static void RefreshClaudeState();
    static bool InstallOpenCode(const char* channel);
    static bool RemoveOpenCode();
    static void RefreshOpenCodeState();
    static bool SyncRepository();

    static Package* Find(const char* name);
    static int  Search(const char* pattern, Package** results, int max_results);
    static int  ListInstalled(Package** results, int max_results);
    static int  ListAll(Package** results, int max_results);

    static Package* GetPackages();
    static int GetPackageCount();
    static Package* GetPackage(int idx);
    static int InstalledCount();
    static int AvailableCount();
    static const char* GetRepositoryHost();
    static const char* GetLastSyncMessage();
    static bool LastSyncSucceeded();
    static int GetPendingUpdateCount();

    // extract an in-memory ustar archive (e.g. the embedded xkeyboard-config
    // tree) into a kvfs base dir. returns true if any entry was written.
    static bool ExtractTar(const char* archive, int archive_len, const char* base_dir);

    // toggled by the kpkg-daemon worker around an install so the inline UI pumps
    // in the download/extract path are suppressed (GUIProcess renders the desktop
    // on demand instead); the synchronous install path leaves it off.
    static void SetBackgroundInstall(bool on);

    // progress of the running v3 install/update (for the daemon status and Settings).
    // phase is idle, index, download, unpack, done or failed. returns percent 0..100.
    static int  GetRepoProgress(char* name_out, int name_max, char* phase_out, int phase_max,
                                unsigned long long* done, unsigned long long* total);
    static bool LastMessageShown();  // the last message already went to the shell as a progress line
    static bool UnsignedOn();   // kurono.kpkg.legacy=1
    static bool RepoSigned();        // the package list in use came from a verified v3 index

    // shell integration
    static int cmd_install(void* sh, int argc, const char** argv, char* out, int mx);
    static int cmd_remove(void* sh, int argc, const char** argv, char* out, int mx);
    static int cmd_update(void* sh, int argc, const char** argv, char* out, int mx);
    static int cmd_search(void* sh, int argc, const char** argv, char* out, int mx);
    static int cmd_list(void* sh, int argc, const char** argv, char* out, int mx);
    static int cmd_info(void* sh, int argc, const char** argv, char* out, int mx);

    static void RegisterCommands(void* shell);

private:
    static Package packages[PKG_MAX_PACKAGES];
    static int package_count;
    static void AddDefaultPackages();
    static Package* FindOrCreate(const char* name);
    static int ParseRepositoryManifest(const char* manifest);
    static int ParseIndexJson(const char* json);
    static void AdoptRepoItems();      // signed v3 index -> packages[]
    static void PruneFakeDefaults();
    static void LazyRepo();            // load the cached verified index once
};
