// host_test.cpp: runs the Store catalog's pure code (inflate, XML, YAML, tar, builder, reader) on real files.
//   g++ -O2 -DSTORE_HOST -I src -o host_test tools/store/test/host_test.cpp
//   host_test OUT.bin  alpine=Components-x86_64.xml.gz  debian=Components-amd64.yml.gz  [icons=FILE.tar.gz ...]  [q=query ...]
// prints counts, timings, peak memory and a few searches.
#include "store/store_inflate.h"
#include "store/store_xml.h"
#include "store/store_yaml.h"
#include "store/store_tar.h"
#include "store/store_pkgidx.h"
#include "store/store_build.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>

using namespace StoreP;

struct FileSrc { FILE* f; uint8_t buf[65536]; uint64_t total; };
static int rd(void* c, const uint8_t** b) {
    FileSrc* s = (FileSrc*)c;
    size_t n = fread(s->buf, 1, sizeof(s->buf), s->f);
    *b = s->buf; s->total += n;
    return (int)n;
}
static double now() { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static long maxrss_kb() { struct rusage u; getrusage(RUSAGE_SELF, &u); return u.ru_maxrss; }

struct XmlSink { XmlReader* x; uint64_t out; };
static bool xml_w(void* c, const uint8_t* d, uint32_t n) { XmlSink* s = (XmlSink*)c; s->out += n; return s->x->Feed(d, n); }
struct YamlSink { YamlReader* y; uint64_t out; };
static bool yaml_w(void* c, const uint8_t* d, uint32_t n) { YamlSink* s = (YamlSink*)c; s->out += n; s->y->Feed(d, n); return true; }

struct TarCtx { Builder* b; uint64_t wanted, total, wbytes; };
static bool tar_begin(void* c, const char* name, uint64_t size) {
    TarCtx* t = (TarCtx*)c; t->total++;
    const char* base = name; for (const char* p = name; *p; p++) if (*p == '/') base = p + 1;
    if (size > (1u << 20)) return false;
    if (t->b->IconWanted(base)) { t->wanted++; t->wbytes += size; return true; }
    return false;
}
static void tar_data(void*, const uint8_t*, uint32_t) {}
static void tar_end(void*, bool) {}
struct TarSink { TarReader* t; };
static bool tar_w(void* c, const uint8_t* d, uint32_t n) { ((TarSink*)c)->t->Feed(d, n); return true; }

struct SizeCtx { Builder* b; int src; uint32_t hit; };
static void size_rec(void* c, const char* pkg, uint64_t dl, uint64_t inst) {
    SizeCtx* s = (SizeCtx*)c;
    if (s->b->WantsPkg(s->src, pkg)) { s->b->SetSize(s->src, pkg, dl, inst); s->hit++; }
}
struct PkgTarCtx { PkgIdxReader* p; bool on; };
static bool pk_begin(void* c, const char* name, uint64_t) { PkgTarCtx* t = (PkgTarCtx*)c; t->on = !strcmp(name, "APKINDEX"); return t->on; }
static void pk_data(void* c, const uint8_t* d, uint32_t n) { ((PkgTarCtx*)c)->p->Feed(d, n); }
static void pk_end(void*, bool) {}
struct PkgSink { PkgIdxReader* p; };
static bool pk_w(void* c, const uint8_t* d, uint32_t n) { ((PkgSink*)c)->p->Feed(d, n); return true; }

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage\n"); return 2; }
    Builder* b = new Builder(); b->Init();
    double t0 = now();
    for (int i = 2; i < argc; i++) {
        const char* a = argv[i];
        bool alp = !strncmp(a, "alpine=", 7), deb = !strncmp(a, "debian=", 7), ico = !strncmp(a, "icons=", 6);
        bool apk = !strncmp(a, "apkindex=", 9), dpk = !strncmp(a, "packages=", 9);
        if (!alp && !deb && !ico && !apk && !dpk) continue;
        FileSrc* fs = new FileSrc(); fs->total = 0; fs->f = fopen(strchr(a, '=') + 1, "rb");
        if (!fs->f) { fprintf(stderr, "cannot open %s\n", a); return 1; }
        Inflate* z = Inflate::Make();
        double s = now(); int rc;
        if (alp) {
            b->BeginSource(StoreCat::SRC_ALPINE, "");
            XmlReader* x = new XmlReader(); x->Reset(Builder::x_start, Builder::x_end, Builder::x_text, b);
            XmlSink sink = { x, 0 };
            rc = z->Gunzip(rd, fs, xml_w, &sink);
            x->Finish();
            printf("alpine: rc=%d gz=%llu xml=%llu comps=%u skipped=%u bad=%u added=%u merged=%u  %.2fs\n", rc, (unsigned long long)fs->total,
                   (unsigned long long)sink.out, b->st_components, b->st_skipped_type, b->st_bad, b->st_added, b->st_merged, now() - s);
            delete x;
        } else if (apk || dpk) {
            PkgIdxReader* p = new PkgIdxReader(); SizeCtx sc = { b, apk ? StoreCat::SRC_ALPINE : StoreCat::SRC_DEBIAN, 0 };
            p->Reset(dpk, size_rec, &sc);
            if (apk) {
                TarReader* t = new TarReader(); PkgTarCtx pc = { p, false };
                t->Reset(pk_begin, pk_data, pk_end, &pc);
                TarSink ts = { t };
                rc = z->Gunzip(rd, fs, tar_w, &ts);
                delete t;
            } else {
                PkgSink ps = { p };
                rc = z->Gunzip(rd, fs, pk_w, &ps);
            }
            p->Finish();
            printf("%s: rc=%d gz=%llu records=%llu sized=%u  %.2fs\n", apk ? "apkindex" : "packages", rc, (unsigned long long)fs->total, (unsigned long long)p->records, sc.hit, now() - s);
            delete p;
        } else if (deb) {
            b->BeginSource(StoreCat::SRC_DEBIAN, "");
            YamlReader* y = new YamlReader(); y->Init(Builder::y_want, Builder::y_scalar, Builder::y_doc, b);
            YamlSink sink = { y, 0 };
            rc = z->Gunzip(rd, fs, yaml_w, &sink);
            y->Finish();
            printf("debian: rc=%d gz=%llu yml=%llu lines=%llu yamlerrors=%llu comps=%u skipped=%u bad=%u added=%u merged=%u  %.2fs\n", rc, (unsigned long long)fs->total,
                   (unsigned long long)sink.out, (unsigned long long)y->lines, (unsigned long long)y->errors, b->st_components, b->st_skipped_type, b->st_bad, b->st_added, b->st_merged, now() - s);
            y->Free(); delete y;
        } else {
            TarReader* t = new TarReader(); TarCtx tc = { b, 0, 0, 0 };
            t->Reset(tar_begin, tar_data, tar_end, &tc);
            TarSink ts = { t };
            rc = z->Gunzip(rd, fs, tar_w, &ts);
            printf("icons: rc=%d gz=%llu files=%llu wanted=%llu (%llu bytes)  %.2fs\n", rc, (unsigned long long)fs->total, (unsigned long long)tc.total,
                   (unsigned long long)tc.wanted, (unsigned long long)tc.wbytes, now() - s);
            delete t;
        }
        Inflate::Free(z); fclose(fs->f); delete fs;
    }
    uint32_t dropped = b->DropMissingIcons();
    printf("records=%u pool=%u KB dropped-icon-names=%u maxrss=%ld KB\n", b->nrec, b->pool_len / 1024, dropped, maxrss_kb());
    uint32_t len = 0;
    double f0 = now();
    uint8_t* blob = b->Finalize((uint32_t)time(0), &len);
    if (!blob) { printf("finalize failed\n"); return 1; }
    printf("catalog.bin = %u bytes (%.2fs to finalize)\n", len, now() - f0);
    FILE* o = fopen(argv[1], "wb"); fwrite(blob, 1, len, o); fclose(o);
    StoreCat::Reader r;
    if (!r.Open(blob, len)) { printf("reader rejected the image\n"); return 1; }
    int withicon = 0, withshots = 0, withdesc = 0, withrel = 0, withdev = 0, withlic = 0, both = 0, onlya = 0, onlyd = 0, age = 0, withsz = 0;
    int bycat[7] = {0};
    for (int i = 0; i < r.Count(); i++) {
        StoreCat::App a; r.Get(i, &a);
        if (*a.icon_file || *a.icon_url) withicon++;
        if (a.nshots) withshots++;
        if (*a.description) withdesc++; if (a.release_unix) withrel++; if (*a.developer) withdev++; if (*a.licence) withlic++;
        if ((a.avail & 6) == 6) both++; else if (a.avail & 2) onlya++; else if (a.avail & 4) onlyd++;
        if (a.age) age++; if (a.installed_size[1] || a.installed_size[2]) withsz++;
        for (int c = 0; c < 7; c++) if ((a.cat_mask >> c) & 1) bycat[c]++;
    }
    printf("with icon %d, screenshots %d, description %d, release %d, developer %d, licence %d, rated %d, sizes %d | both %d only-alpine %d only-debian %d\n",
           withicon, withshots, withdesc, withrel, withdev, withlic, age, withsz, both, onlya, onlyd);
    printf("categories:"); for (int c = 0; c < 7; c++) printf(" %s=%d", StoreCat::cat_name(c), bycat[c]); printf("\n");
    int out[16];
    int n = r.Popular(-1, out, 12);
    printf("popular:"); for (int i = 0; i < n; i++) { StoreCat::App a; r.Get(out[i], &a); printf(" %s(%u)", a.name, a.popularity); } printf("\n");
    for (int i = 2; i < argc; i++) {
        if (strncmp(argv[i], "q=", 2)) continue;
        double s = now(); int reps = 200; for (int k = 0; k < reps; k++) n = r.Search(argv[i] + 2, out, 8);
        double per = (now() - s) / reps * 1e6;
        printf("search '%s' (%.0f us):", argv[i] + 2, per);
        for (int k = 0; k < n && k < 6; k++) { StoreCat::App a; r.Get(out[k], &a); printf(" [%s]", a.name); }
        printf("\n");
    }
    StoreCat::App a;
    if (r.Get(r.FindId("org.mozilla.firefox"), &a) || r.Get(r.FindPkg(1, "firefox"), &a) || r.Get(r.FindPkg(2, "firefox-esr"), &a)) {
        printf("sample: id=%s name=%s dev=%s lic=%s ver=%s rel=%u shots=%d icon=%s url=%s pkgs=%s/%s/%s age=%d pop=%d\n  summary=%s\n  home=%s\n  desc=%.300s\n",
               a.id, a.name, a.developer, a.licence, a.version, a.release_unix, a.nshots, a.icon_file, a.icon_url, a.pkg[0], a.pkg[1], a.pkg[2], a.age, a.popularity, a.summary, a.homepage, a.description);
        for (int k = 0; k < a.nshots; k++) printf("  shot %d: %s | %s\n", k, a.shot_url[k], a.shot_caption[k]);
    }
    printf("total %.2fs maxrss=%ld KB\n", now() - t0, maxrss_kb());
    return 0;
}
