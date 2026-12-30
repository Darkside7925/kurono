// opencode installer, included by pkgmgr.cpp
// `kpkg install opencode` works like claude: OpenCode's own release from github
// (the sha256 github lists for the file must match), plus the musl c++ runtime
// it needs, from alpine's signed repository through kapk. https is done by
// kfetch. the program is kept as the OPENCODE file on the KURONO partition and
// loaded when started, so an installed copy costs no memory. no key or login is
// read, sent or logged.

static const char* OC_API    = "https://api.github.com/repos/anomalyco/opencode/releases/";
static const char* OC_DL     = "https://github.com/anomalyco/opencode/releases/download/";
static const char* OC_ASSET  = "opencode-linux-x64-baseline-musl.tar.gz";   // no avx: kurono does not enable it
static const char* OC_MARKER = "/etc/kpkg/opencode.version";
static const char* OC_ALPINE = "https://dl-cdn.alpinelinux.org/alpine/v3.23/main/x86_64/";
static const char* OC_STAGE  = "/system/stage/oc";

static void oc_say(const char* s) {
    SerialLogger::Log("[kpkg] opencode: ");
    SerialLogger::Log(s);
    SerialLogger::Log("\r\n");
    char b[260];
    int n = pa(b, 0, sizeof(b), s);
    n = pac(b, n, sizeof(b), '\n');
    KuronoShell::EmitIncrementalRange(b, 0, n);
}

static bool oc_fail(const char* a, const char* b = nullptr) {
    char m[240];
    int n = pa(m, 0, sizeof(m), a);
    if (b) n = pa(m, n, sizeof(m), b);
    pset_sync_message(m);
    return false;
}

// kfetch or kapk, with their one line of output
static int oc_run(const char* prog, const char** av, char* why, int why_max) {
    why[0] = 0;
    if (!KVFS::Exists(prog)) return -1;
    if (!Userspace::IsReady()) Userspace::Init();
    Process* proc = ElfLoader::LoadELF64FromVFS(prog, av[0]);
    if (!proc) return -1;
    const char* envp[] = { "PATH=/usr/bin", "HOME=/root", nullptr };
    LinuxSyscall::ClearConsoleOutput();
    AdminGate::StageLease lease(proc->pid);
    int rc = Userspace::RunProcessWithArgs(proc, av, envp);
    int n = LinuxSyscall::ReadConsoleOutput(why, why_max - 1);
    if (n < 0) n = 0;
    why[n] = 0;
    for (int i = 0; i < n; i++) if (why[i] == '\n' || why[i] == '\r') why[i] = ' ';
    Scheduler::DestroyProcess(proc);
    return rc;
}

static bool oc_fetch(const char* url, const char* range, const char* out) {
    char why[300];
    const char* av[8];
    int ac = 0;
    av[ac++] = "kfetch"; av[ac++] = "-q";
    if (range) { av[ac++] = "-r"; av[ac++] = range; }
    av[ac++] = url; av[ac++] = out; av[ac] = nullptr;
    int rc = -2;
    const uint64_t t0 = Timer::GetRealMs64();
    for (int attempt = 0; attempt < 3; attempt++) {
        if (KuronoShell::IsCommandCancelRequested()) return oc_fail("Install interrupted (Ctrl+C).");
        g_cl_sink_hi = 0;
        rc = oc_run("/usr/bin/kfetch", av, why, sizeof(why));
        if (rc == 0) {
            KVFSNode* nd = KVFS::Resolve(out);
            OpenCodeHost::LogFetch(out, nd ? nd->size : 0, Timer::GetRealMs64() - t0, 0, attempt + 1);
            return true;
        }
        SerialLogger::Log("[kpkg] opencode: fetch failed: ");
        SerialLogger::Log(why);
        SerialLogger::Log("\r\n");
    }
    OpenCodeHost::LogFetch(out, 0, Timer::GetRealMs64() - t0, rc, 3);   // [oc] the failed download too
    return oc_fail("Download failed: ", why);
}

// the value of a "key" at or after p, before end: quoted text or digits
static const char* oc_json(const char* p, const char* end, const char* key, char* out, int max) {
    int kn = 0; while (key[kn]) kn++;
    for (; p + kn + 2 < end && *p; p++) {
        if (*p != '"') continue;
        int i = 0;
        while (i < kn && p[1 + i] == key[i]) i++;
        if (i < kn || p[1 + kn] != '"') continue;
        const char* v = p + kn + 2;
        while (v < end && (*v == ':' || *v == ' ' || *v == '\n' || *v == '\r' || *v == '\t')) v++;
        const bool quoted = *v == '"';
        if (quoted) v++;
        int n = 0;
        while (v < end && *v && n < max - 1 && (quoted ? *v != '"' : (*v >= '0' && *v <= '9'))) out[n++] = *v++;
        out[n] = 0;
        return v;
    }
    return nullptr;
}

struct OcGz { const uint8_t* in; uint64_t in_n; uint8_t* out; uint64_t cap, n; uint64_t next_ui; };
static int oc_gz_read(void* c, const uint8_t** buf) {
    OcGz* g = (OcGz*)c;
    int n = g->in_n > (1u << 20) ? (1 << 20) : (int)g->in_n;
    *buf = g->in; g->in += n; g->in_n -= (uint64_t)n;
    return n;
}
static bool oc_gz_write(void* c, const uint8_t* buf, uint32_t n) {
    OcGz* g = (OcGz*)c;
    if (g->n + n > g->cap) return false;
    memcpy(g->out + g->n, buf, n);
    g->n += n;
    if (g->n >= g->next_ui) { g->next_ui = g->n + (8u << 20); if (!g_kpkg_bg_install) KuronoShell::PumpUI(); }
    return true;
}

// the "opencode" member of a ustar archive
static const uint8_t* oc_tar_member(const uint8_t* t, uint64_t n, uint64_t* size) {
    for (uint64_t at = 0; at + 512 <= n && t[at]; ) {
        uint64_t sz = 0;
        for (int i = 124; i < 136; i++) if (t[at + i] >= '0' && t[at + i] <= '7') sz = sz * 8 + (uint64_t)(t[at + i] - '0');
        if (sz > n - at - 512) return nullptr;
        char name[101];
        memcpy(name, t + at, 100); name[100] = 0;
        const char* base = name;
        for (const char* c = name; *c; c++) if (*c == '/') base = c + 1;
        if (peq(base, "opencode") && (t[at + 156] == '0' || t[at + 156] == 0)) { *size = sz; return t + at + 512; }
        at += 512 + ((sz + 511) & ~511ull);
    }
    return nullptr;
}

// libstdc++ and libgcc_s for musl, when this boot has none. alpine's index
// signature and each package's checksum are checked by kapk.
static bool oc_runtime() {
    if (KVFS::Exists("/system/lib/libstdc++.so.6") && KVFS::Exists("/system/lib/libgcc_s.so.1")) return true;
    oc_say("fetching the musl c++ runtime (libstdc++, libgcc) from dl-cdn.alpinelinux.org ...");
    char url[200], idx[64], plan[64], why[300];
    int u = pa(url, 0, sizeof(url), OC_ALPINE); u = pa(url, u, sizeof(url), "APKINDEX.tar.gz");
    int n = pa(idx, 0, sizeof(idx), OC_STAGE); n = pa(idx, n, sizeof(idx), "/APKINDEX.tar.gz");
    n = pa(plan, 0, sizeof(plan), OC_STAGE); n = pa(plan, n, sizeof(plan), "/plan.txt");
    if (!oc_fetch(url, nullptr, idx)) return false;
    {
        const char* av[] = { "kapk", "index", idx, plan, "libstdc++", "libgcc", nullptr };
        if (oc_run("/usr/bin/kapk", av, why, sizeof(why)) != 0) return oc_fail("Alpine's package index was refused: ", why);
    }
    char pl[600];
    int pn = KVFS::ReadFile(plan, pl, sizeof(pl) - 1);
    if (pn <= 0) return oc_fail("kapk wrote no package plan.");
    pl[pn] = 0;
    char* s = pl;
    for (int k = 0; k < 2; k++) {
        char* f[4] = { s, nullptr, nullptr, nullptr };   // name version size Q1sum
        int nf = 1;
        while (*s && *s != '\n') { if (*s == ' ' && nf < 4) { *s = 0; f[nf++] = s + 1; } s++; }
        if (*s) *s++ = 0;
        if (nf != 4) return oc_fail("The package plan is malformed.");
        char apk[64], root[64], list[64];
        u = pa(url, 0, sizeof(url), OC_ALPINE); u = pa(url, u, sizeof(url), f[0]); u = pac(url, u, sizeof(url), '-');
        u = pa(url, u, sizeof(url), f[1]); u = pa(url, u, sizeof(url), ".apk");
        n = pa(apk, 0, sizeof(apk), OC_STAGE); n = pa(apk, n, sizeof(apk), k ? "/1.apk" : "/0.apk");
        n = pa(root, 0, sizeof(root), OC_STAGE); n = pa(root, n, sizeof(root), k ? "/r1" : "/r0");
        n = pa(list, 0, sizeof(list), OC_STAGE); n = pa(list, n, sizeof(list), "/list.txt");
        if (!oc_fetch(url, nullptr, apk)) return false;
        KVFS::Mkdirs(root);
        const char* av[] = { "kapk", "unpack", apk, f[3], root, list, nullptr };
        if (oc_run("/usr/bin/kapk", av, why, sizeof(why)) != 0) return oc_fail("A runtime package was refused: ", why);
        const char* lib = peq(f[0], "libgcc") ? "usr/lib/libgcc_s.so.1" : "usr/lib/libstdc++.so.6";
        const char* dst = peq(f[0], "libgcc") ? "/system/lib/libgcc_s.so.1" : "/system/lib/libstdc++.so.6";
        const char* n83 = peq(f[0], "libgcc") ? "LIBGCCS SO " : "LIBSTDC SO ";
        char src[128];
        int m = pa(src, 0, sizeof(src), root); m = pac(src, m, sizeof(src), '/'); m = pa(src, m, sizeof(src), lib);
        KVFSNode* node = KVFS::Resolve(src);   // follows the libstdc++.so.6 link
        if (!node || node->size < 4096) return oc_fail("The package has no ", lib);
        const uint32_t sz = node->size;
        uint8_t* lb = (uint8_t*)PMM::AllocBytes((sz + 4095) & ~4095u);
        if (!lb) return oc_fail("Not enough free memory.");
        const bool ok = KVFS::ReadFile(src, lb, sz) == (int)sz;
        KVFS::Mkdirs("/system/lib");
        const bool put = ok && KVFS::WriteFile(dst, lb, sz) >= 0;
        if (put && DiskLog::WriteRootFileReplace(n83, lb, sz) != 0)
            oc_say("the c++ runtime could not be written to the KURONO partition; it is there for this boot only");
        PMM::FreeBytes(lb, (sz + 4095) & ~4095u);
        if (!put) return oc_fail("Could not install ", lib);
    }
    return true;
}

void PackageManager::RefreshOpenCodeState() {
    Package* pkg = FindOrCreate("opencode");
    if (!pkg) return;
    char v[32];
    int n = KVFS::ReadFile(OC_MARKER, v, sizeof(v) - 1);
    if (n > 0 && OpenCodeHost::Installed()) {
        v[n] = 0;
        for (int i = 0; i < n; i++) if (v[i] == '\n') v[i] = 0;
        pcpy(pkg->version, v, (int)sizeof(pkg->version));
        pcpy(pkg->latest_version, v, (int)sizeof(pkg->latest_version));
        pkg->state = PKG_INSTALLED;
    } else if (pkg->state == PKG_INSTALLED) {
        pkg->state = PKG_AVAILABLE;
    }
    pcpy(pkg->description, "OpenCode (official release)", PKG_MAX_DESC);
    pcpy(pkg->category, "apps", (int)sizeof(pkg->category));
}

bool PackageManager::InstallOpenCode(const char* channel) {
    if (!channel || !channel[0]) channel = "latest";
    if (!TCPStack::IsUp()) return oc_fail("The network is not up yet; try again in a moment.");
    if (!KVFS::Exists("/usr/bin/kfetch") || !KVFS::Exists("/usr/bin/kapk")) return oc_fail("This build has no kfetch/kapk helper.");
    KVFS::Mkdirs("/system/stage");
    KVFS::Mkdirs(OC_STAGE);

    // the release: version, size and the sha256 github lists.
    char url[260], meta[64];
    int u = pa(url, 0, sizeof(url), OC_API);
    if (peq(channel, "latest")) u = pa(url, u, sizeof(url), "latest");
    else if (cl_is_version(channel)) { u = pa(url, u, sizeof(url), "tags/v"); u = pa(url, u, sizeof(url), channel); }
    else return oc_fail("Usage: kpkg install opencode [latest|X.Y.Z]");
    int n = pa(meta, 0, sizeof(meta), OC_STAGE); n = pa(meta, n, sizeof(meta), "/release.json");
    oc_say("checking the release at api.github.com ...");
    if (!oc_fetch(url, nullptr, meta)) return false;
    const int JMAX = 1 << 20;
    char* js = (char*)KernelHeap::Alloc(JMAX);
    if (!js) return oc_fail("Not enough free memory.");
    n = KVFS::ReadFile(meta, js, JMAX - 1);
    KVFS::Unlink(meta);
    js[n > 0 ? n : 0] = 0;
    const char* end = js + (n > 0 ? n : 0);
    char tag[32] = "", val[96] = "", digest[96] = "", szs[24] = "";
    oc_json(js, end, "tag_name", tag, sizeof(tag));
    const char* at = js;
    while ((at = oc_json(at, end, "name", val, sizeof(val))) != nullptr && !peq(val, OC_ASSET)) {}
    if (at) {
        const char* stop = oc_json(at, end, "browser_download_url", val, sizeof(val));
        if (!stop) stop = end;
        oc_json(at, stop, "size", szs, sizeof(szs));
        oc_json(at, stop, "digest", digest, sizeof(digest));
    }
    KernelHeap::Free(js);
    uint64_t want = 0;
    for (const char* c = szs; *c; c++) want = want * 10 + (uint64_t)(*c - '0');
    const char* hex = digest;
    const char* pre = "sha256:";
    while (*pre && *hex == *pre) { hex++; pre++; }
    int hl = 0; while (hex[hl]) hl++;
    if (tag[0] != 'v' || !cl_is_version(tag + 1)) return oc_fail("The release list could not be read.");
    if (*pre || hl != 64) return oc_fail("The release has no sha256 for ", OC_ASSET);
    if (want < (16ull << 20) || want > (512ull << 20)) return oc_fail("The release size is implausible; refusing.");
    const char* ver = tag + 1;
    {
        char b[160];
        int k = pa(b, 0, sizeof(b), "version ");
        k = pa(b, k, sizeof(b), ver);
        k = pa(b, k, sizeof(b), ", ");
        k = pai(b, k, sizeof(b), (unsigned int)(want >> 20));
        k = pa(b, k, sizeof(b), " MB");
        oc_say(b);
    }
    char have[32] = "";
    n = KVFS::ReadFile(OC_MARKER, have, sizeof(have) - 1);
    if (n > 0) { have[n] = 0; for (int i = 0; i < n; i++) if (have[i] == '\n') have[i] = 0; }
    if (peq(have, ver) && OpenCodeHost::Installed()) {
        if (!oc_runtime()) return false;
        oc_say("already installed and current");
        pset_sync_message("OpenCode is already installed and current.");
        return true;
    }

    if (!oc_runtime()) return false;

    // 2. the tarball, in 16 MB ranges into one buffer
    const uint64_t alloc = (want + 4095) & ~4095ull;
    uint8_t* buf = (uint8_t*)PMM::AllocBytes((size_t)alloc);
    if (!buf) return oc_fail("Not enough free memory for the download.");
    KVFS::Unlink(CL_SINK);
    KVFS::CreateFile(CL_SINK);
    KVFSNode* sink = KVFS::Resolve(CL_SINK);
    if (!sink) { PMM::FreeBytes(buf, (size_t)alloc); return oc_fail("Could not create the download sink."); }
    g_cl_sink = buf; g_cl_sink_cap = want;
    sink->dev_write = cl_sink_write;
    u = pa(url, 0, sizeof(url), OC_DL); u = pa(url, u, sizeof(url), tag); u = pac(url, u, sizeof(url), '/');
    u = pa(url, u, sizeof(url), OC_ASSET);
    oc_say("downloading from github.com (https) ...");
    bool ok = true;
    for (uint64_t first = 0; first < want && ok; first += CL_RANGE) {
        uint64_t last = first + CL_RANGE - 1;
        if (last >= want) last = want - 1;
        char rng[48];
        int r = pai(rng, 0, sizeof(rng), (unsigned int)first);
        r = pac(rng, r, sizeof(rng), '-');
        r = pai(rng, r, sizeof(rng), (unsigned int)last);
        g_cl_sink_base = first;
        ok = oc_fetch(url, rng, CL_SINK);
        if (ok && g_cl_sink_hi != last + 1) ok = oc_fail("The download was cut short.");
        if (ok && ((first / CL_RANGE) % 3 == 2 || last + 1 == want)) {
            char b[96];
            int k = pa(b, 0, sizeof(b), "downloaded ");
            k = pai(b, k, sizeof(b), (unsigned int)((last + 1) >> 20));
            k = pa(b, k, sizeof(b), " / ");
            k = pai(b, k, sizeof(b), (unsigned int)(want >> 20));
            pa(b, k, sizeof(b), " MB");
            oc_say(b);
        }
        if (!g_kpkg_bg_install) KuronoShell::PumpUI();
    }
    sink->dev_write = nullptr;
    KVFS::Unlink(CL_SINK);
    g_cl_sink = nullptr;
    if (!ok) { PMM::FreeBytes(buf, (size_t)alloc); return false; }

    // 3. verify
    oc_say("verifying sha256 ...");
    sha256_ctx sc;
    sha_init(&sc);
    for (uint64_t off = 0; off < want; off += (8ull << 20)) {
        uint64_t c = want - off > (8ull << 20) ? (8ull << 20) : want - off;
        sha_update(&sc, buf + off, (int)c);
        if (!g_kpkg_bg_install) KuronoShell::PumpUI();
    }
    uint8_t dg[32];
    char got[65];
    sha_final(&sc, dg);
    sha_hex(dg, got);
    if (!peq(got, hex)) {
        PMM::FreeBytes(buf, (size_t)alloc);
        return oc_fail("Checksum verification failed: the download does not match the release. Nothing was installed.");
    }
    oc_say("sha256 matches the release");

    // 4. unpack
    const uint64_t un = (uint64_t)buf[want - 4] | ((uint64_t)buf[want - 3] << 8) | ((uint64_t)buf[want - 2] << 16) | ((uint64_t)buf[want - 1] << 24);
    if (un < (16ull << 20) || un > (1024ull << 20)) { PMM::FreeBytes(buf, (size_t)alloc); return oc_fail("The unpacked size is implausible."); }
    const uint64_t ualloc = (un + 4095) & ~4095ull;
    uint8_t* tar = (uint8_t*)PMM::AllocBytes((size_t)ualloc);
    StoreP::Inflate* z = StoreP::Inflate::Make();
    OcGz gz{ buf, want, tar, un, 0, 0 };
    oc_say("unpacking ...");
    const int zr = (tar && z) ? z->Gunzip(oc_gz_read, &gz, oc_gz_write, &gz) : -1;
    StoreP::Inflate::Free(z);
    PMM::FreeBytes(buf, (size_t)alloc);
    uint64_t bsz = 0;
    const uint8_t* bin = zr == 0 ? oc_tar_member(tar, gz.n, &bsz) : nullptr;
    if (!bin || bsz < 4096 || bin[0] != 0x7F || bin[1] != 'E' || bin[2] != 'L' || bin[3] != 'F') {
        if (tar) PMM::FreeBytes(tar, (size_t)ualloc);
        return oc_fail("The archive could not be unpacked into an opencode program.");
    }
    memmove(tar, bin, (size_t)bsz);   // page aligned at the start of the same buffer

    // 5. keep it on the KURONO partition; without room it stays in memory
    OpenCodeHost::Forget();
    oc_say("writing the OPENCODE file to the KURONO partition ...");
    const int wr = DiskLog::WriteRootFileReplace("OPENCODE   ", tar, (uint32_t)bsz);
    bool ram = false;
    if (wr == 0) {
        PMM::FreeBytes(tar, (size_t)ualloc);
    } else {
        oc_say(DiskLog::RootFileMsg(wr));
        ram = OpenCodeHost::Adopt(tar, bsz);
        if (!ram) { PMM::FreeBytes(tar, (size_t)ualloc); return oc_fail("Could not keep the program: ", DiskLog::RootFileMsg(wr)); }
        // the rest of the buffer past the program stays allocated until reboot
    }
    KVFS::Mkdirs("/etc/kpkg");
    char m[40];
    int k = pa(m, 0, sizeof(m), ver);
    pac(m, k, sizeof(m), '\n');
    KVFS::WriteString(OC_MARKER, m);
    RefreshOpenCodeState();
    if (!PMM::ImageWindowFullyReserved() && !PMM::TryReserveImageWindow())
        oc_say("note: the fixed-image memory window is busy; reboot before running opencode");
    if (PersistStore::Available()) PersistStore::SaveTree();
    pset_sync_message(ram ? "OpenCode is installed for this boot only (no room on the KURONO partition)."
                          : "OpenCode installed from github.com.");
    return true;
}

bool PackageManager::RemoveOpenCode() {
    if (!OpenCodeHost::Installed() && !KVFS::Exists(OC_MARKER)) { pset_sync_message("OpenCode is not installed."); return false; }
    OpenCodeHost::Forget();
    const int r = DiskLog::RemoveRootFile("OPENCODE   ");
    KVFS::Unlink(OC_MARKER);
    RefreshOpenCodeState();
    if (PersistStore::Available()) PersistStore::SaveTree();
    if (r != 0 && r != 2) return oc_fail("The OPENCODE file could not be removed: ", DiskLog::RootFileMsg(r));
    pset_sync_message("OpenCode removed.");
    return true;
}
