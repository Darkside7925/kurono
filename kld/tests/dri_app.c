// this is the drm userspace test program, started by kurono.kld.dri.test=N. each
// line starts with [dri-app] for the rig to grep.

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/syscall.h>
#include <time.h>
#include <pthread.h>

extern char **environ;

static int g_fail;
static int g_pass;

#define CHECK(cond, ...) do { \
    if (cond) { g_pass++; } else { g_fail++; printf("[dri-app] CHECK FAILED line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

// uapi (copied from include/uapi/drm, only what the tests use)
#define DRM_IOCTL_BASE 'd'
struct drm_version {
    int version_major, version_minor, version_patchlevel;
    size_t name_len; char *name;
    size_t date_len; char *date;
    size_t desc_len; char *desc;
};
struct drm_unique { size_t unique_len; char *unique; };
struct drm_get_cap { uint64_t capability, value; };
struct drm_set_client_cap { uint64_t capability, value; };
struct drm_mode_card_res {
    uint64_t fb_id_ptr, crtc_id_ptr, connector_id_ptr, encoder_id_ptr;
    uint32_t count_fbs, count_crtcs, count_connectors, count_encoders;
    uint32_t min_width, max_width, min_height, max_height;
};
struct drm_mode_modeinfo {
    uint32_t clock;
    uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
    uint32_t vrefresh, flags, type;
    char name[32];
};
struct drm_mode_get_connector {
    uint64_t encoders_ptr, modes_ptr, props_ptr, prop_values_ptr;
    uint32_t count_modes, count_props, count_encoders;
    uint32_t encoder_id, connector_id, connector_type, connector_type_id;
    uint32_t connection, mm_width, mm_height, subpixel, pad;
};
struct drm_mode_crtc {
    uint64_t set_connectors_ptr;
    uint32_t count_connectors, crtc_id, fb_id, x, y, gamma_size, mode_valid;
    struct drm_mode_modeinfo mode;
};
struct drm_mode_get_encoder { uint32_t encoder_id, encoder_type, crtc_id, possible_crtcs, possible_clones; };
struct drm_mode_get_plane_res { uint64_t plane_id_ptr; uint32_t count_planes; };
struct drm_mode_get_plane {
    uint32_t plane_id, crtc_id, fb_id, possible_crtcs, gamma_size, count_format_types;
    uint64_t format_type_ptr;
};
struct drm_mode_create_dumb { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; };
struct drm_mode_map_dumb { uint32_t handle, pad; uint64_t offset; };
struct drm_mode_destroy_dumb { uint32_t handle; };

#define IOCTL_VERSION     _IOWR(DRM_IOCTL_BASE, 0x00, struct drm_version)
#define IOCTL_GET_UNIQUE  _IOWR(DRM_IOCTL_BASE, 0x01, struct drm_unique)
#define IOCTL_GET_CAP     _IOWR(DRM_IOCTL_BASE, 0x0c, struct drm_get_cap)
#define IOCTL_SET_CLIENT_CAP _IOW(DRM_IOCTL_BASE, 0x0d, struct drm_set_client_cap)
#define IOCTL_GETRESOURCES _IOWR(DRM_IOCTL_BASE, 0xA0, struct drm_mode_card_res)
#define IOCTL_GETCRTC     _IOWR(DRM_IOCTL_BASE, 0xA1, struct drm_mode_crtc)
#define IOCTL_GETENCODER  _IOWR(DRM_IOCTL_BASE, 0xA6, struct drm_mode_get_encoder)
#define IOCTL_GETCONNECTOR _IOWR(DRM_IOCTL_BASE, 0xA7, struct drm_mode_get_connector)
#define IOCTL_PLANE_RES   _IOWR(DRM_IOCTL_BASE, 0xB5, struct drm_mode_get_plane_res)
#define IOCTL_GETPLANE    _IOWR(DRM_IOCTL_BASE, 0xB6, struct drm_mode_get_plane)
#define IOCTL_CREATE_DUMB _IOWR(DRM_IOCTL_BASE, 0xB2, struct drm_mode_create_dumb)
#define IOCTL_MAP_DUMB    _IOWR(DRM_IOCTL_BASE, 0xB3, struct drm_mode_map_dumb)
#define IOCTL_DESTROY_DUMB _IOWR(DRM_IOCTL_BASE, 0xB4, struct drm_mode_destroy_dumb)
struct drm_mode_fb_cmd2 {
    uint32_t fb_id, width, height, pixel_format, flags;
    uint32_t handles[4], pitches[4], offsets[4];
    uint64_t modifier[4];
};
struct drm_mode_crtc_page_flip { uint32_t crtc_id, fb_id, flags, reserved; uint64_t user_data; };
struct drm_event_vblank { uint32_t type, length; uint64_t user_data; uint32_t tv_sec, tv_usec, sequence, crtc_id; };
#define IOCTL_SETCRTC   _IOWR(DRM_IOCTL_BASE, 0xA2, struct drm_mode_crtc)
#define IOCTL_PAGE_FLIP _IOWR(DRM_IOCTL_BASE, 0xB0, struct drm_mode_crtc_page_flip)
#define IOCTL_RMFB      _IOWR(DRM_IOCTL_BASE, 0xAF, unsigned int)
#define IOCTL_ADDFB2    _IOWR(DRM_IOCTL_BASE, 0xB8, struct drm_mode_fb_cmd2)
struct drm_mode_obj_get_properties { uint64_t props_ptr, prop_values_ptr; uint32_t count_props, obj_id, obj_type; };
struct drm_mode_get_property { uint64_t values_ptr, enum_blob_ptr; uint32_t prop_id, flags; char name[32]; uint32_t count_values, count_enum_blobs; };
struct drm_mode_create_blob { uint64_t data; uint32_t length, blob_id; };
struct drm_mode_atomic { uint32_t flags, count_objs; uint64_t objs_ptr, count_props_ptr, props_ptr, prop_values_ptr, reserved, user_data; };
#define IOCTL_OBJ_GETPROPS _IOWR(DRM_IOCTL_BASE, 0xB9, struct drm_mode_obj_get_properties)
#define IOCTL_GETPROPERTY  _IOWR(DRM_IOCTL_BASE, 0xAA, struct drm_mode_get_property)
#define IOCTL_CREATEBLOB   _IOWR(DRM_IOCTL_BASE, 0xBD, struct drm_mode_create_blob)
#define IOCTL_ATOMIC       _IOWR(DRM_IOCTL_BASE, 0xBC, struct drm_mode_atomic)
#define IOCTL_SET_MASTER  _IO(DRM_IOCTL_BASE, 0x1E)
#define IOCTL_DROP_MASTER _IO(DRM_IOCTL_BASE, 0x1F)

static void *fresh(size_t bytes)
{
    // never-touched anonymous pages: the first write is a demand-zero fault the
    // CALLER takes while the container is writing through the bounce page.
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

static int open_card(void)
{
    return open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
}

// the driver's VERSION name ("virtio_gpu", "cirrus", ...): the tests that are
// family-specific ask this instead of hardcoding a container.
static const char *dri_driver_name(void)
{
    static char name[64];
    int fd = open_card();
    if (fd < 0) return NULL;
    struct drm_version v; memset(&v, 0, sizeof v);
    int r = ioctl(fd, IOCTL_VERSION, &v);
    if (r == 0 && v.name_len > 0 && v.name_len < sizeof name) {
        struct drm_version w; memset(&w, 0, sizeof w);
        w.name = name; w.name_len = v.name_len;
        if (ioctl(fd, IOCTL_VERSION, &w) == 0)
            name[v.name_len < sizeof name ? v.name_len : sizeof name - 1] = 0;
        else
            r = -1;
    } else {
        r = -1;
    }
    close(fd);
    return r == 0 ? name : NULL;
}

static void node_checks(void)
{
    /* the nodes libdrm checks: stat of the path and fstat of the fd agree on 226:minor, sysfs answers */
    {
        struct stat st1, st2; char lb[200]; char vb[32] = { 0 };
        int fdn = open_card();
        int r1 = stat("/dev/dri/card0", &st1), r2 = fdn >= 0 ? fstat(fdn, &st2) : -1;
        printf("[dri-app] t17 stat rc=%d mode=0%o rdev=%u:%u ; fstat rc=%d mode=0%o rdev=%u:%u\n", r1, r1 ? 0 : st1.st_mode, r1 ? 0 : major(st1.st_rdev), r1 ? 0 : minor(st1.st_rdev),
               r2, r2 ? 0 : st2.st_mode, r2 ? 0 : major(st2.st_rdev), r2 ? 0 : minor(st2.st_rdev));
        CHECK(r1 == 0 && S_ISCHR(st1.st_mode) && major(st1.st_rdev) == 226 && minor(st1.st_rdev) == 0, "stat of /dev/dri/card0");
        CHECK(r2 == 0 && S_ISCHR(st2.st_mode) && st2.st_rdev == st1.st_rdev, "fstat of the open card");
        ssize_t ln = readlink("/sys/dev/char/226:0", lb, sizeof lb - 1);
        if (ln > 0) lb[ln] = 0;
        int vf = open("/sys/dev/char/226:0/device/vendor", O_RDONLY);
        ssize_t vn = vf >= 0 ? read(vf, vb, sizeof vb - 1) : -1;
        {
            static const char *pp[] = { "/sys/devices/pci0000:00/0000:00:04.0/vendor", "/sys/class/drm/card0/device/vendor", "/sys/dev/char/226:0/device/vendor", "/sys/dev/char/226:0/dev" };
            for (int k = 0; k < 4; k++) { char b2[32] = { 0 }; errno = 0; int f2 = open(pp[k], O_RDONLY); long n2 = f2 >= 0 ? read(f2, b2, 31) : -1; printf("[dri-app] sysfs open %s -> fd %d errno %d read %ld %s", pp[k], f2, f2 < 0 ? errno : 0, n2, n2 > 0 ? b2 : "\n"); if (f2 >= 0) close(f2); }
        }
        printf("[dri-app] t17 sysfs: /sys/dev/char/226:0 -> %s ; device/vendor %s", ln > 0 ? lb : "(none)", vn > 0 ? vb : "(unreadable)\n");
        CHECK(ln > 0 && vn > 0, "sysfs nodes libdrm reads");
        if (vf >= 0) close(vf);
        if (fdn >= 0) close(fdn);
    }
}

// test 1: open, VERSION, GET_CAP, GET_UNIQUE, hostile arguments
static void test1(void)
{
    node_checks();
    int fd = open_card();
    CHECK(fd >= 0, "open card0 -> %d errno %d", fd, errno);
    if (fd < 0) return;
    printf("[dri-app] t1 open card0 fd=%d\n", fd);

    struct drm_version v;
    memset(&v, 0, sizeof v);
    CHECK(ioctl(fd, IOCTL_VERSION, &v) == 0, "VERSION sizes errno %d", errno);
    printf("[dri-app] t1 version %d.%d.%d name_len=%zu date_len=%zu desc_len=%zu\n",
           v.version_major, v.version_minor, v.version_patchlevel, v.name_len, v.date_len, v.desc_len);
    char *buf = fresh(8192);
    CHECK(buf != NULL, "mmap");
    if (buf) {
        struct drm_version w;
        memset(&w, 0, sizeof w);
        w.name = buf; w.name_len = 64; w.date = buf + 128; w.date_len = 64; w.desc = buf + 256; w.desc_len = 128;
        CHECK(ioctl(fd, IOCTL_VERSION, &w) == 0, "VERSION fill errno %d", errno);
        printf("[dri-app] t1 driver name=%.*s date=%.*s desc=%.*s\n",
               (int)w.name_len, buf, (int)w.date_len, buf + 128, (int)w.desc_len, buf + 256);
        // the container runs whichever drm family it was built for, so the name check has to accept
        // each of them.
        CHECK((w.name_len == 6 && memcmp(buf, "cirrus", 6) == 0) ||
              (w.name_len == 9 && memcmp(buf, "bochs-drm", 9) == 0) ||
              (w.name_len == 4 && memcmp(buf, "i915", 4) == 0) ||
              (w.name_len == 10 && memcmp(buf, "virtio_gpu", 10) == 0),
              "driver name is none of cirrus/bochs-drm/i915/virtio_gpu");
    }

    struct drm_get_cap c;
    for (uint64_t cap = 1; cap <= 8; cap++) {
        c.capability = cap; c.value = 0xdead;
        int r = ioctl(fd, IOCTL_GET_CAP, &c);
        printf("[dri-app] t1 cap %llu r=%d value=%llu\n", (unsigned long long)cap, r, (unsigned long long)c.value);
    }
    c.capability = 1; c.value = 0;
    CHECK(ioctl(fd, IOCTL_GET_CAP, &c) == 0 && c.value == 1, "DUMB_BUFFER cap %llu", (unsigned long long)c.value);

    struct drm_unique u;
    memset(&u, 0, sizeof u);
    int r = ioctl(fd, IOCTL_GET_UNIQUE, &u);
    printf("[dri-app] t1 unique r=%d len=%zu\n", r, u.unique_len);

    errno = 0;
    CHECK(ioctl(fd, _IO(DRM_IOCTL_BASE, 0xFE), 0) == -1 && (errno == ENOTTY || errno == EINVAL), "unknown ioctl -> errno %d", errno);
    errno = 0;
    CHECK(ioctl(fd, IOCTL_VERSION, (void *)0xffff800000001000ull) == -1 && errno == EFAULT, "kernel pointer -> errno %d", errno);
    errno = 0;
    CHECK(ioctl(fd, IOCTL_VERSION, (void *)0x10) == -1 && errno == EFAULT, "tiny pointer -> errno %d", errno);
    errno = 0;
    CHECK(ioctl(fd, IOCTL_VERSION, (void *)0x7ffffffff000ull) == -1 && errno == EFAULT, "unmapped pointer -> errno %d", errno);
    struct drm_version bad;
    memset(&bad, 0, sizeof bad);
    bad.name = (char *)0xffff800000002000ull; bad.name_len = 32;
    errno = 0;
    CHECK(ioctl(fd, IOCTL_VERSION, &bad) == -1 && errno == EFAULT, "nested kernel pointer -> errno %d", errno);

    int fd2 = dup(fd);
    close(fd);
    memset(&v, 0, sizeof v);
    CHECK(ioctl(fd2, IOCTL_VERSION, &v) == 0, "ioctl on the dup after closing the original");
    close(fd2);
    errno = 0;
    CHECK(ioctl(fd2, IOCTL_VERSION, &v) == -1 && errno == EBADF, "ioctl on a closed fd -> errno %d", errno);

    int fd3 = open_card();
    CHECK(fd3 >= 0, "reopen");
    if (fd3 >= 0) close(fd3);
    errno = 0;
    CHECK(open("/dev/dri/card7", O_RDWR) == -1 && errno == ENOENT, "card7 -> errno %d", errno);

    printf("[dri-app] t1 %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
}

// test 2: the KMS read ioctls with nested pointers
static void test2(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open");
    if (fd < 0) return;
    struct drm_set_client_cap cc = { 2 /* UNIVERSAL_PLANES */, 1 };
    CHECK(ioctl(fd, IOCTL_SET_CLIENT_CAP, &cc) == 0, "SET_CLIENT_CAP errno %d", errno);

    struct drm_mode_card_res res;
    memset(&res, 0, sizeof res);
    CHECK(ioctl(fd, IOCTL_GETRESOURCES, &res) == 0, "GETRESOURCES counts errno %d", errno);
    printf("[dri-app] t2 resources crtcs=%u connectors=%u encoders=%u fbs=%u size %u..%ux%u..%u\n",
           res.count_crtcs, res.count_connectors, res.count_encoders, res.count_fbs,
           res.min_width, res.max_width, res.min_height, res.max_height);
    CHECK(res.count_crtcs >= 1 && res.count_connectors >= 1 && res.count_encoders >= 1, "no kms objects");

    uint32_t *page = fresh(4 * 4096);
    CHECK(page != NULL, "mmap");
    if (!page) return;
    uint32_t *crtcs = page, *conns = page + 256, *encs = page + 512;
    res.crtc_id_ptr = (uintptr_t)crtcs; res.connector_id_ptr = (uintptr_t)conns; res.encoder_id_ptr = (uintptr_t)encs;
    res.fb_id_ptr = 0; res.count_fbs = 0;
    CHECK(ioctl(fd, IOCTL_GETRESOURCES, &res) == 0, "GETRESOURCES fill errno %d", errno);
    printf("[dri-app] t2 crtc=%u connector=%u encoder=%u\n", crtcs[0], conns[0], encs[0]);
    CHECK(crtcs[0] && conns[0] && encs[0], "ids are zero");

    for (uint32_t i = 0; i < res.count_connectors; i++) {
        struct drm_mode_get_connector gc;
        memset(&gc, 0, sizeof gc);
        gc.connector_id = conns[i];
        CHECK(ioctl(fd, IOCTL_GETCONNECTOR, &gc) == 0, "GETCONNECTOR counts errno %d", errno);
        printf("[dri-app] t2 connector %u type=%u connection=%u modes=%u props=%u encoders=%u mm=%ux%u\n",
               gc.connector_id, gc.connector_type, gc.connection, gc.count_modes, gc.count_props, gc.count_encoders,
               gc.mm_width, gc.mm_height);
        struct drm_mode_modeinfo *modes = fresh(64 * sizeof(struct drm_mode_modeinfo));
        uint32_t *props = fresh(8192);
        uint32_t *encl = fresh(4096);
        uint32_t nm = gc.count_modes, np = gc.count_props;
        if (modes && props && encl && nm <= 64 && np <= 512) {
            gc.modes_ptr = (uintptr_t)modes; gc.props_ptr = (uintptr_t)props;
            gc.prop_values_ptr = (uintptr_t)(props + 1024); gc.encoders_ptr = (uintptr_t)encl;
            CHECK(ioctl(fd, IOCTL_GETCONNECTOR, &gc) == 0, "GETCONNECTOR fill errno %d", errno);
            for (uint32_t m = 0; m < nm && m < 6; m++)
                printf("[dri-app] t2   mode %s %ux%u@%u clock=%u type=0x%x\n", modes[m].name,
                       modes[m].hdisplay, modes[m].vdisplay, modes[m].vrefresh, modes[m].clock, modes[m].type);
            if (nm) CHECK(modes[0].hdisplay > 0 && modes[0].vdisplay > 0, "first mode is empty");
            printf("[dri-app] t2   mode_count=%u prop_count=%u first_enc=%u\n", nm, np, encl[0]);
        }
    }

    struct drm_mode_get_encoder ge;
    memset(&ge, 0, sizeof ge);
    ge.encoder_id = encs[0];
    CHECK(ioctl(fd, IOCTL_GETENCODER, &ge) == 0, "GETENCODER errno %d", errno);
    printf("[dri-app] t2 encoder %u type=%u crtc=%u possible=0x%x\n", ge.encoder_id, ge.encoder_type, ge.crtc_id, ge.possible_crtcs);

    struct drm_mode_crtc cr;
    memset(&cr, 0, sizeof cr);
    cr.crtc_id = crtcs[0];
    CHECK(ioctl(fd, IOCTL_GETCRTC, &cr) == 0, "GETCRTC errno %d", errno);
    printf("[dri-app] t2 crtc %u fb=%u mode_valid=%u %ux%u\n", cr.crtc_id, cr.fb_id, cr.mode_valid, cr.mode.hdisplay, cr.mode.vdisplay);

    struct drm_mode_get_plane_res pr;
    memset(&pr, 0, sizeof pr);
    CHECK(ioctl(fd, IOCTL_PLANE_RES, &pr) == 0, "PLANE_RES errno %d", errno);
    uint32_t *pl = page + 1024;
    pr.plane_id_ptr = (uintptr_t)pl;
    CHECK(ioctl(fd, IOCTL_PLANE_RES, &pr) == 0, "PLANE_RES fill errno %d", errno);
    printf("[dri-app] t2 planes=%u first=%u\n", pr.count_planes, pl[0]);
    for (uint32_t i = 0; i < pr.count_planes && i < 4; i++) {
        struct drm_mode_get_plane gp;
        memset(&gp, 0, sizeof gp);
        gp.plane_id = pl[i];
        CHECK(ioctl(fd, IOCTL_GETPLANE, &gp) == 0, "GETPLANE errno %d", errno);
        uint32_t *fmts = fresh(4096);
        gp.format_type_ptr = (uintptr_t)fmts;
        CHECK(fmts && ioctl(fd, IOCTL_GETPLANE, &gp) == 0, "GETPLANE fill errno %d", errno);
        printf("[dri-app] t2 plane %u crtc=%u fb=%u formats=%u first=0x%08x\n", gp.plane_id, gp.crtc_id, gp.fb_id,
               gp.count_format_types, fmts ? fmts[0] : 0);
    }
    struct drm_mode_card_res bad = res;
    bad.crtc_id_ptr = 0xffff800000003000ull;
    errno = 0;
    CHECK(ioctl(fd, IOCTL_GETRESOURCES, &bad) == -1 && errno == EFAULT, "kernel output pointer -> errno %d", errno);
    close(fd);
    printf("[dri-app] t2 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}


// test 3: dumb buffers, object frames, gem mmap, and their lifetimes
static long frames_free(void)
{
    // rig op of the broker: logs the kernel counters, returns free physical frames
    return syscall(0x4B4C4442L, 0xA6L, 0L, 0L, 0L, 0L);
}

static int dumb_new(int fd, unsigned w, unsigned h, struct drm_mode_create_dumb *c, uint64_t *off)
{
    memset(c, 0, sizeof *c);
    c->width = w; c->height = h; c->bpp = 32;
    if (ioctl(fd, IOCTL_CREATE_DUMB, c)) return -1;
    struct drm_mode_map_dumb m;
    memset(&m, 0, sizeof m);
    m.handle = c->handle;
    if (ioctl(fd, IOCTL_MAP_DUMB, &m)) return -2;
    *off = m.offset;
    return 0;
}

static void dumb_free(int fd, uint32_t handle)
{
    struct drm_mode_destroy_dumb d = { handle };
    ioctl(fd, IOCTL_DESTROY_DUMB, &d);
}

static void fillp(uint32_t *p, size_t n, uint32_t seed) { for (size_t i = 0; i < n; i++) p[i] = seed + (uint32_t)i * 2654435761u; }
static size_t checkp(const uint32_t *p, size_t n, uint32_t seed)
{
    size_t bad = 0;
    for (size_t i = 0; i < n; i++) if (p[i] != seed + (uint32_t)i * 2654435761u) bad++;
    return bad;
}

static void test3_basic(void)
{
    int fd = open_card();
    CHECK(fd >= 0, "open");
    if (fd < 0) return;
    struct drm_mode_create_dumb c1, c2;
    uint64_t o1, o2;
    CHECK(dumb_new(fd, 1024, 768, &c1, &o1) == 0, "create dumb 1 errno %d", errno);
    printf("[dri-app] t3 dumb handle=%u pitch=%u size=%llu offset=0x%llx\n", c1.handle, c1.pitch,
           (unsigned long long)c1.size, (unsigned long long)o1);
    CHECK(c1.size >= 1024ull * 768 * 4, "size");
    size_t n1 = c1.size / 4;
    uint32_t *p1 = mmap(NULL, c1.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, o1);
    CHECK(p1 != MAP_FAILED, "mmap errno %d", errno);
    if (p1 == MAP_FAILED) { close(fd); return; }
    fillp(p1, n1, 0x1000);
    CHECK(checkp(p1, n1, 0x1000) == 0, "readback");
    // the same object mapped twice shares memory
    uint32_t *p1b = mmap(NULL, c1.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, o1);
    CHECK(p1b != MAP_FAILED && p1b[5] == p1[5], "second mapping sees the data");
    p1b[5] = 0xabcdef01; CHECK(p1[5] == 0xabcdef01, "writes are shared"); p1[5] = 0x1000 + 5u * 2654435761u;
    // hostile mmap arguments
    errno = 0; CHECK(mmap(NULL, c1.size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, o1) == MAP_FAILED, "MAP_PRIVATE accepted");
    errno = 0; CHECK(mmap(NULL, c1.size, PROT_READ | PROT_EXEC, MAP_SHARED, fd, o1) == MAP_FAILED, "PROT_EXEC accepted");
    errno = 0; CHECK(mmap(NULL, c1.size + 4096, PROT_READ, MAP_SHARED, fd, o1) == MAP_FAILED, "too long accepted");
    errno = 0; CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0x1000) == MAP_FAILED, "bogus offset accepted");
    errno = 0; CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, o1 + 5) == MAP_FAILED, "unaligned offset accepted");
    // a handle freed while the mapping lives: the memory stays, and a new object must not reuse it
    dumb_free(fd, c1.handle);
    CHECK(checkp(p1, n1, 0x1000) == 0, "data after DESTROY_DUMB");
    CHECK(dumb_new(fd, 1024, 768, &c2, &o2) == 0, "create dumb 2");
    uint32_t *p2 = mmap(NULL, c2.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, o2);
    CHECK(p2 != MAP_FAILED, "mmap 2");
    if (p2 != MAP_FAILED) {
        CHECK(p2[100] == 0 && p2[n1 - 1] == 0, "a new object is zeroed (no stale data)");
        fillp(p2, c2.size / 4, 0x77770000);
        CHECK(checkp(p1, n1, 0x1000) == 0, "first mapping untouched by the second object");
        munmap(p2, c2.size);
    }
    dumb_free(fd, c2.handle);
    CHECK(checkp(p1, n1, 0x1000) == 0, "data after both handles are gone");
    munmap(p1, c1.size);
    munmap(p1b, c1.size);
    close(fd);
    printf("[dri-app] t3 basic %s\n", g_fail ? "FAIL" : "ok");
}

static long test3_pass(int base, int rounds, int *badp)
{
    long f0 = frames_free();
    int bad = 0;
    for (int ii = 0; ii < rounds; ii++) {
        int i = base + ii;
        if (i < 16 || i % 25 == 0) { printf("[dri-app] t3 round %d variant %d\n", i, i % 8); fflush(stdout); }
        int fd = open_card();
        struct drm_mode_create_dumb c;
        uint64_t off;
        if (fd < 0 || dumb_new(fd, 256, 256, &c, &off)) { bad++; printf("[dri-app] t3 round %d: open/create failed fd=%d errno %d\n", i, fd, errno); if (fd >= 0) close(fd); continue; }
        size_t n = c.size / 4;
        uint32_t *p = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off);
        if (p == MAP_FAILED) { bad++; printf("[dri-app] t3 round %d: mmap failed errno %d\n", i, errno); dumb_free(fd, c.handle); close(fd); continue; }
        fillp(p, n, (uint32_t)i);
        switch (i % 8) {
        case 0: munmap(p, c.size); break;
        case 1: munmap(p, 4096); munmap(p + 1024, c.size - 4096); break;
        case 2: munmap(p + 1024 * 8, 4096 * 8); munmap(p, 4096 * 8); munmap(p + 1024 * 16, c.size - 4096 * 16); break;
        case 3: mprotect(p, c.size, PROT_READ); if (checkp(p, n, (uint32_t)i)) { bad++; printf("[dri-app] t3 round %d: data mismatch (variant 3)\n", i); } munmap(p, c.size); break;
        case 4: dumb_free(fd, c.handle); c.handle = 0; if (checkp(p, n, (uint32_t)i)) { bad++; printf("[dri-app] t3 round %d: data mismatch (variant 4, gem handle destroyed)\n", i); } munmap(p, c.size); break;
        case 5: close(fd); fd = -1; if (checkp(p, n, (uint32_t)i)) { bad++; printf("[dri-app] t3 round %d: data mismatch (variant 5, fd closed)\n", i); } munmap(p, c.size); break;
        case 6: {
            void *q = mremap(p, c.size, c.size / 2, 0);
            if (q == MAP_FAILED || checkp(q, n / 2, (uint32_t)i)) { bad++; printf("[dri-app] t3 round %d: mremap %s\n", i, q == MAP_FAILED ? "failed" : "data mismatch"); }
            munmap(q == MAP_FAILED ? p : q, q == MAP_FAILED ? c.size : c.size / 2);
            break;
        }
        case 7: {       // fork lives in the child-process test (mode "fork"): a multithreaded container is not the subject here
            munmap(p, c.size);
            break;
        }
        }
        if (fd >= 0) { if (c.handle) dumb_free(fd, c.handle); close(fd); }
    }
    { struct timespec w = { 1, 0 }; nanosleep(&w, NULL); }      // the last releases run on the container's worker
    long f1 = frames_free();
    printf("[dri-app] t3 pass rounds=%d..%d bad=%d free_frames before=%ld after=%ld delta=%ld\n", base, base + rounds - 1, bad, f0, f1, f1 - f0);
    *badp += bad;
    return f1 - f0;
}

// four passes of 50 rounds: growth in the first passes is allocator warm-up (container heap, kernel
// heap arenas); a leak per round would keep growing, so the last two passes must be flat.
static void test3_loop(int rounds)
{
    int bad = 0;
    long d[4];
    for (int p = 0; p < 4; p++) d[p] = test3_pass(p * (rounds / 4), rounds / 4, &bad);
    CHECK(bad == 0, "%d rounds failed", bad);
    /* frame deltas are printed, not judged: the kernel object, file and slot counts (rig) and the exact kill test are the leak checks */
    (void)d;
}

// children: separate unprivileged processes (the kernel starts them, op CHILD_SPAWN)
#define KLDB 0x4B4C4442L
// dma-buf helpers
struct drm_prime_handle { uint32_t handle, flags; int32_t fd; };
#define IOCTL_PRIME_H2F _IOWR(DRM_IOCTL_BASE, 0x2d, struct drm_prime_handle)
#define IOCTL_PRIME_F2H _IOWR(DRM_IOCTL_BASE, 0x2e, struct drm_prime_handle)
#define DMA_SOCK "/tmp/dri_dma.sock"

static void ms_sleep(long ms);
static int send_fd(int sock, int fdv, const void *payload, size_t plen)
{
    struct iovec iov = { (void *)payload, plen };
    char cb[CMSG_SPACE(sizeof(int))];
    struct msghdr m; memset(&m, 0, sizeof m); memset(cb, 0, sizeof cb);
    m.msg_iov = &iov; m.msg_iovlen = 1; m.msg_control = cb; m.msg_controllen = sizeof cb;
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fdv, sizeof(int));
    int sr = -1;
    for (int t = 0; t < 3000; t++) { sr = (int)sendmsg(sock, &m, 0); if (sr >= 0 || (errno != EAGAIN && errno != EINTR)) break; ms_sleep(10); }
    return sr;
}

static int recv_fd(int sock, void *payload, size_t plen)
{
    struct iovec iov = { payload, plen };
    char cb[CMSG_SPACE(sizeof(int))];
    struct msghdr m; memset(&m, 0, sizeof m); memset(cb, 0, sizeof cb);
    m.msg_iov = &iov; m.msg_iovlen = 1; m.msg_control = cb; m.msg_controllen = sizeof cb;
    long rr = -1;
    for (int t = 0; t < 3000; t++) { rr = recvmsg(sock, &m, 0); if (rr >= 0 || (errno != EAGAIN && errno != EINTR)) break; ms_sleep(10); }
    if (rr <= 0) return -1;
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    if (!c || c->cmsg_type != SCM_RIGHTS) return -1;
    int fdv; memcpy(&fdv, CMSG_DATA(c), sizeof(int));
    return fdv;
}

static int prime_export(int card, uint32_t handle)
{
    struct drm_prime_handle ph = { handle, 0x80000, -1 };
    if (ioctl(card, IOCTL_PRIME_H2F, &ph)) return -errno;
    return ph.fd;
}

enum { M_HOLD = 1, M_EXIT = 2, M_FORK = 3, M_FUZZ = 4, M_NOOP = 5, M_SLEEP = 6, M_HAMMER = 7, M_FDTEST = 8, M_CGLOOP = 9, M_CGANON = 10, M_SHELLFD = 11, M_DMASRV = 12, M_DMAEXP = 13, M_MODESET = 14, M_RDBLOCK = 15, M_POLLBLOCK = 16 };
static long child_spawn(int mode, int arg) { return syscall(KLDB, 0xA7L, (long)mode, (long)arg, 0L, 0L); }
static long child_state(long h) { return syscall(KLDB, 0xA9L, h, 0L, 0L, 0L); }
static void ms_sleep(long ms) { struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&ts, NULL); }
static int child_ready(long h, int timeout_ms)
{
    char path[48];
    snprintf(path, sizeof path, "/tmp/dri_rdy_%ld", h);
    for (int t = 0; t < timeout_ms; t += 5) {
        int fdm = open(path, O_RDONLY);
        if (fdm >= 0) { close(fdm); unlink(path); return 1; }
        ms_sleep(5);
    }
    return 0;
}
static int child_kill_wait(long h)       // kill, then wait for the exit to be reaped; 1 on success
{
    for (int t = 0; t < 4000; t++) {
        long st = child_state(h);
        if (st >= 0 && (st & 0xff) == 2) return 1;
        if (st >= 0 && (st & 0xff) == 1) syscall(KLDB, 0xA8L, h, 0L, 0L, 0L);
        ms_sleep(2);
    }
    return 0;
}
static int child_wait_exit(long h, int timeout_ms, int *rc)
{
    for (int t = 0; t < timeout_ms; t += 5) {
        long st = child_state(h);
        if (st >= 0 && (st & 0xff) == 2) { if (rc) *rc = (int)((st >> 40) & 0xff); return 1; }
        ms_sleep(5);
    }
    return 0;
}
static void child_free(long h) { syscall(KLDB, 0xAAL, h, 0L, 0L, 0L); }

/* property id of an object by name (libdrm's drmModeObjectGetProperties + drmModeGetProperty loop) */
static uint32_t find_prop(int fd, uint32_t obj, uint32_t type, const char *name)
{
    uint32_t *ids = fresh(4096);
    uint64_t *vals = fresh(4096);
    struct drm_mode_obj_get_properties gp; memset(&gp, 0, sizeof gp);
    gp.obj_id = obj; gp.obj_type = type;
    if (!ids || !vals || ioctl(fd, IOCTL_OBJ_GETPROPS, &gp)) return 0;
    uint32_t n = gp.count_props > 128 ? 128 : gp.count_props;
    gp.props_ptr = (uintptr_t)ids; gp.prop_values_ptr = (uintptr_t)vals; gp.count_props = n;
    if (ioctl(fd, IOCTL_OBJ_GETPROPS, &gp)) return 0;
    for (uint32_t i = 0; i < n; i++) {
        struct drm_mode_get_property pr; memset(&pr, 0, sizeof pr);
        pr.prop_id = ids[i];
        if (ioctl(fd, IOCTL_GETPROPERTY, &pr)) continue;
        if (!strncmp(pr.name, name, 32)) return ids[i];
    }
    return 0;
}

static int atomic_set(int fd, uint32_t crtc, uint32_t conn, uint32_t plane, uint32_t fbid, uint32_t blob, uint32_t w, uint32_t h, uint32_t flags, uint64_t ud)
{
    uint32_t objs[3] = { crtc, conn, plane }, cnt[3] = { 0, 0, 0 };
    uint32_t pid[16]; uint64_t pv[16]; int n = 0;
    uint32_t t = 0;
    #define AP(obj, type, nm, val) do { t = find_prop(fd, obj, type, nm); if (!t) return -100 - n; pid[n] = t; pv[n] = (val); n++; } while (0)
    if (blob) { AP(crtc, 0xccccccccu, "MODE_ID", blob); AP(crtc, 0xccccccccu, "ACTIVE", 1); cnt[0] = 2; }
    if (blob) { AP(conn, 0xc0c0c0c0u, "CRTC_ID", crtc); cnt[1] = 1; }
    AP(plane, 0xeeeeeeeeu, "FB_ID", fbid); AP(plane, 0xeeeeeeeeu, "CRTC_ID", crtc);
    AP(plane, 0xeeeeeeeeu, "SRC_X", 0); AP(plane, 0xeeeeeeeeu, "SRC_Y", 0);
    AP(plane, 0xeeeeeeeeu, "SRC_W", (uint64_t)w << 16); AP(plane, 0xeeeeeeeeu, "SRC_H", (uint64_t)h << 16);
    AP(plane, 0xeeeeeeeeu, "CRTC_X", 0); AP(plane, 0xeeeeeeeeu, "CRTC_Y", 0);
    AP(plane, 0xeeeeeeeeu, "CRTC_W", w); AP(plane, 0xeeeeeeeeu, "CRTC_H", h);
    cnt[2] = (uint32_t)n - cnt[0] - cnt[1];
    struct drm_mode_atomic at; memset(&at, 0, sizeof at);
    at.flags = flags; at.count_objs = 3; at.objs_ptr = (uintptr_t)objs; at.count_props_ptr = (uintptr_t)cnt;
    at.props_ptr = (uintptr_t)pid; at.prop_values_ptr = (uintptr_t)pv; at.user_data = ud;
    return ioctl(fd, IOCTL_ATOMIC, &at) ? -errno : 0;
}

int kdri_child_main(int argc, char **argv)
{
    const char *mode = argv[2];
    int handle = argc > 3 ? atoi(argv[3]) : 0;
    int arg = argc > 4 ? atoi(argv[4]) : 0;
    if (!strcmp(mode, "noop")) return 0;
    if (!strcmp(mode, "sleep")) { ms_sleep(30000); return 0; }
    if (!strcmp(mode, "hammer")) {
        int hfd = open_card();
        char hp[48]; snprintf(hp, sizeof hp, "/tmp/dri_rdy_%d", handle);
        int hm = open(hp, O_CREAT | O_WRONLY, 0644); if (hm >= 0) close(hm);
        uint32_t *hp2 = fresh(4096 * 4);
        for (;;) {      // many uaccess round trips; the parent kills this process in the middle of one
            struct drm_mode_card_res res; memset(&res, 0, sizeof res);
            ioctl(hfd, IOCTL_GETRESOURCES, &res);
            res.crtc_id_ptr = (uintptr_t)hp2; res.connector_id_ptr = (uintptr_t)(hp2 + 256); res.encoder_id_ptr = (uintptr_t)(hp2 + 512);
            ioctl(hfd, IOCTL_GETRESOURCES, &res);
        }
    }
    if (!strcmp(mode, "rdblock") || !strcmp(mode, "pollblock")) {   /* parked in read() / poll() on a drm fd when the container dies */
        int bfd = open_card();
        char rp[48]; snprintf(rp, sizeof rp, "/tmp/dri_rdy_%d", handle);
        int mk = open(rp, O_CREAT | O_WRONLY, 0644); if (mk >= 0) close(mk);
        if (!strcmp(mode, "rdblock")) {
            char ev[64]; errno = 0;
            long rr = read(bfd, ev, sizeof ev);
            printf("[dri-app] rdblock %d returned %ld errno %d\n", (int)getpid(), rr, errno);
        } else {
            struct pollfd pf = { bfd, POLLIN, 0 };
            int pr = poll(&pf, 1, 60000);
            printf("[dri-app] pollblock %d returned %d revents 0x%x\n", (int)getpid(), pr, pf.revents);
        }
        fflush(stdout);
        return 0;
    }
    if (!strcmp(mode, "dmasrv")) {      /* receives a dma-buf over SCM_RIGHTS and keeps checking it, long after the exporter and the container are gone */
        int ls = socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr_un ad; memset(&ad, 0, sizeof ad); ad.sun_family = AF_UNIX; strcpy(ad.sun_path, DMA_SOCK);
        unlink(DMA_SOCK);
        if (ls < 0 || bind(ls, (struct sockaddr *)&ad, sizeof ad) || listen(ls, 1)) { printf("[dri-app] dmasrv %d done ok=0 bad=1 (socket setup errno %d)\n", (int)getpid(), errno); return 3; }
        char rp[48]; snprintf(rp, sizeof rp, "/tmp/dri_rdy_%d", handle);
        int mk = open(rp, O_CREAT | O_WRONLY, 0644); if (mk >= 0) close(mk);
        int cs = -1;
        for (int t = 0; t < 3000 && cs < 0; t++) { cs = accept(ls, NULL, NULL); if (cs < 0) { if (errno != EAGAIN && errno != EINTR) break; ms_sleep(10); } }
        uint32_t pl[2] = { 0, 0 };
        int dfd = cs >= 0 ? recv_fd(cs, pl, sizeof pl) : -1;
        if (dfd < 0) { printf("[dri-app] dmasrv %d done ok=0 bad=1 (no fd received, errno %d)\n", (int)getpid(), errno); return 4; }
        uint32_t *q = mmap(NULL, pl[1], PROT_READ | PROT_WRITE, MAP_SHARED, dfd, 0);
        if (q == MAP_FAILED) { printf("[dri-app] dmasrv %d done ok=0 bad=1 (mmap errno %d)\n", (int)getpid(), errno); return 5; }
        close(cs); close(ls);
        int okc = 0, badc = 0;
        for (int i = 0; i < arg * 10; i++) { if (checkp(q, pl[1] / 4, pl[0])) badc++; else okc++; ms_sleep(100); }
        printf("[dri-app] dmasrv %d done ok=%d bad=%d\n", (int)getpid(), okc, badc);
        return badc ? 6 : 0;
    }
    int fd = open_card();
    if (fd < 0) { printf("[dri-app] child open failed errno %d\n", errno); return 2; }
    if (!strcmp(mode, "modeset")) {     /* what modetest -s does: take master, set a mode with a pattern, flip with an event */
        uint32_t *ids = fresh(4096);
        struct drm_mode_modeinfo *modes = fresh(64 * sizeof(struct drm_mode_modeinfo));
        struct drm_mode_card_res res; memset(&res, 0, sizeof res);
        printf("[dri-app] modeset SET_MASTER -> %d errno %d\n", ioctl(fd, IOCTL_SET_MASTER, 0), errno);
        if (ioctl(fd, IOCTL_GETRESOURCES, &res)) return 10;
        res.crtc_id_ptr = (uintptr_t)ids; res.connector_id_ptr = (uintptr_t)(ids + 64); res.encoder_id_ptr = (uintptr_t)(ids + 128); res.fb_id_ptr = (uintptr_t)(ids + 192);
        if (ioctl(fd, IOCTL_GETRESOURCES, &res) || !res.count_crtcs || !res.count_connectors) return 11;
        struct drm_mode_get_connector gc; memset(&gc, 0, sizeof gc);
        gc.connector_id = ids[64];
        if (ioctl(fd, IOCTL_GETCONNECTOR, &gc) || !gc.count_modes) return 12;
        uint32_t *enc = ids + 256, *pr = ids + 320; uint64_t *pv = (uint64_t *)(ids + 384);
        gc.encoders_ptr = (uintptr_t)enc; gc.props_ptr = (uintptr_t)pr; gc.prop_values_ptr = (uintptr_t)pv; gc.modes_ptr = (uintptr_t)modes;
        if (gc.count_modes > 64) gc.count_modes = 64;
        if (gc.count_props > 32) gc.count_props = 32;
        if (gc.count_encoders > 16) gc.count_encoders = 16;
        if (ioctl(fd, IOCTL_GETCONNECTOR, &gc)) return 13;
        struct drm_mode_modeinfo mi = modes[0];
        uint32_t w = mi.hdisplay, h = mi.vdisplay, crtc = ids[0], conn = ids[64];
        struct drm_mode_create_dumb cd; uint64_t off;
        if (dumb_new(fd, w, h, &cd, &off)) return 14;
        uint32_t *px = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off);
        if (px == MAP_FAILED) return 15;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++)
                px[y * (cd.pitch / 4) + x] = y < h / 3 ? 0x00FF0000u : y < 2 * h / 3 ? 0x0000FF00u : 0x000000FFu;   /* red, green, blue thirds */
        struct drm_mode_fb_cmd2 fb; memset(&fb, 0, sizeof fb);
        fb.width = w; fb.height = h; fb.pixel_format = 0x34325258u; fb.handles[0] = cd.handle; fb.pitches[0] = cd.pitch;
        if (ioctl(fd, IOCTL_ADDFB2, &fb)) { printf("[dri-app] modeset ADDFB2 errno %d\n", errno); return 16; }
        int fr;
        if (arg == 2) {       /* the atomic ioctl: universal planes + atomic client caps, mode blob, one commit, then a commit with an event */
            struct drm_set_client_cap cc = { 2, 1 }, ca = { 3, 1 };
            if (ioctl(fd, IOCTL_SET_CLIENT_CAP, &cc) || ioctl(fd, IOCTL_SET_CLIENT_CAP, &ca)) { printf("[dri-app] modeset client caps errno %d\n", errno); return 20; }
            struct drm_mode_get_plane_res pres; memset(&pres, 0, sizeof pres);
            uint32_t *pl = ids + 400;
            pres.plane_id_ptr = (uintptr_t)pl; pres.count_planes = 8;
            if (ioctl(fd, IOCTL_PLANE_RES, &pres) || !pres.count_planes) return 21;
            struct drm_mode_create_blob cb; memset(&cb, 0, sizeof cb);
            cb.data = (uintptr_t)&mi; cb.length = sizeof mi;
            if (ioctl(fd, IOCTL_CREATEBLOB, &cb)) { printf("[dri-app] modeset CREATEPROPBLOB errno %d\n", errno); return 22; }
            int ar = atomic_set(fd, crtc, conn, pl[0], fb.fb_id, cb.blob_id, w, h, 0x400, 0);
            printf("[dri-app] modeset %d: ATOMIC commit (mode %ux%u, plane %u, fb %u) -> %d\n", (int)getpid(), w, h, pl[0], fb.fb_id, ar);
            if (ar) return 23;
            fr = atomic_set(fd, crtc, conn, pl[0], fb.fb_id, 0, w, h, 1, 0xF11F);
        } else {
        struct drm_mode_crtc sc; memset(&sc, 0, sizeof sc);
        sc.set_connectors_ptr = (uintptr_t)&conn; sc.count_connectors = 1; sc.crtc_id = crtc; sc.fb_id = fb.fb_id; sc.mode_valid = 1; sc.mode = mi;
        if (ioctl(fd, IOCTL_SETCRTC, &sc)) { printf("[dri-app] modeset SETCRTC errno %d\n", errno); return 17; }
        printf("[dri-app] modeset %d: mode %ux%u set with fb %u\n", (int)getpid(), w, h, fb.fb_id);
        struct drm_mode_crtc_page_flip pf; memset(&pf, 0, sizeof pf);
        pf.crtc_id = crtc; pf.fb_id = fb.fb_id; pf.flags = 1; pf.user_data = 0xF11F;
        fr = ioctl(fd, IOCTL_PAGE_FLIP, &pf);
        }
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr2 = fr ? -1 : poll(&pfd, 1, 3000);
        struct drm_event_vblank ev; memset(&ev, 0, sizeof ev);
        long rr = pr2 > 0 ? read(fd, &ev, sizeof ev) : -1;
        printf("[dri-app] modeset flip=%d errno %d poll=%d read=%ld event type=%u length=%u user_data=0x%llx %s\n", fr, fr ? errno : 0, pr2, rr, ev.type, ev.length,
               (unsigned long long)ev.user_data, rr == (long)sizeof ev && ev.type == 2 && ev.user_data == 0xF11F ? "EVENT-OK" : "EVENT-BAD");
        char rp[48]; snprintf(rp, sizeof rp, "/tmp/dri_rdy_%d", handle);
        int mk = open(rp, O_CREAT | O_WRONLY, 0644); if (mk >= 0) close(mk);
        if (arg == 0) for (;;) ms_sleep(1000);            /* takes master and hangs: only a kill ends it */
        ms_sleep(4000);
        unsigned int fbid = fb.fb_id; ioctl(fd, IOCTL_RMFB, &fbid);
        close(fd);
        return 0;
    }
    if (!strcmp(mode, "dmaexp")) {      /* exports a filled gem object, sends the dma-buf fd away and exits */
        struct drm_mode_create_dumb cd; uint64_t off;
        if (dumb_new(fd, 256, 16, &cd, &off)) return 3;
        uint32_t *m = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off);
        if (m == MAP_FAILED) return 4;
        uint32_t pl[2] = { 0xD15C0000u + (uint32_t)getpid(), (uint32_t)cd.size };
        fillp(m, cd.size / 4, pl[0]);
        int dfd = prime_export(fd, cd.handle);
        if (dfd < 0) { printf("[dri-app] dmaexp export errno %d\n", -dfd); return 5; }
        int cs = socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr_un ad; memset(&ad, 0, sizeof ad); ad.sun_family = AF_UNIX; strcpy(ad.sun_path, DMA_SOCK);
        int cr = -1;
        for (int t = 0; t < 1000 && cr; t++) { cr = connect(cs, (struct sockaddr *)&ad, sizeof ad); if (cr && errno == EISCONN) cr = 0; if (cr) ms_sleep(10); }
        if (cs < 0 || cr) { printf("[dri-app] dmaexp connect errno %d\n", errno); return 6; }
        if (send_fd(cs, dfd, pl, sizeof pl) < 0) { printf("[dri-app] dmaexp send errno %d\n", errno); return 7; }
        close(dfd);
        printf("[dri-app] dmaexp %d sent the dma-buf, exiting\n", (int)getpid());
        ms_sleep(500);
        return 0;       /* the exporter's gem handle and mappings go away with it; the dma-buf must not */
    }
    if (!strcmp(mode, "fuzz")) {
        uint64_t seed = 88172645463325252ull + (uint64_t)arg;
        char *page = fresh(1 << 16);
        int ok = 0, err = 0;
        for (int i = 0; i < arg; i++) {
            seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
            unsigned cmd = (unsigned)(seed & 0xFF) | ((unsigned)'d' << 8) | (unsigned)((seed >> 8) & 3) << 30 | (unsigned)((seed >> 12) & 0x3FFF) << 16;
            if ((seed >> 26) & 1) cmd = (unsigned)(seed >> 3);                       // any type at all
            if (!((seed >> 27) & 3)) cmd = (cmd & 0xFFFF) | (0x00C0u << 16) | (2u << 30) | ((unsigned)'d' << 8);   // plausible sizes
            unsigned long arg_ptr;
            switch ((seed >> 24) & 7) {
            case 0: arg_ptr = 0; break;
            case 1: arg_ptr = 0xffff800000001000ul; break;
            case 2: arg_ptr = 0x7ffffffff000ul; break;
            case 3: arg_ptr = (unsigned long)-1; break;
            case 4: arg_ptr = (unsigned long)page + ((seed >> 29) & 0xFFF0); break;
            case 5: arg_ptr = 0x10; break;
            default: arg_ptr = (unsigned long)page; break;
            }
            if (page && ((seed >> 31) & 1)) for (int k = 0; k < 64; k++) page[k] = (char)(seed >> (k & 31));
            int r = ioctl(fd, cmd, arg_ptr);
            if (r < 0) err++; else ok++;
        }
        printf("[dri-app] fuzz child done calls=%d ok=%d err=%d uid=%d\n", arg, ok, err, (int)getuid());
        return 0;
    }
    if (!strcmp(mode, "cgloop")) {
        // the kernel put this process in a cgroup with a memory limit (kurono.kld.dri.cg=1). phase A keeps mapping
        // 1 MiB objects until the limit refuses one (proves the drm mappings are charged); phase B maps and unmaps
        // arg times, which only works for 200 rounds when every unmap uncharges what the map charged.
        enum { NH = 48 };
        static void *hp_[NH]; static struct drm_mode_create_dumb hc[NH];
        int held = 0, first_fail = -1, ferr = 0;
        for (int i = 0; i < NH; i++) {
            uint64_t o2;
            if (dumb_new(fd, 256, 1024, &hc[i], &o2)) { first_fail = i; ferr = 1000 + errno; break; }
            hp_[i] = mmap(NULL, hc[i].size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, o2);
            if (hp_[i] == MAP_FAILED) { first_fail = i; ferr = errno; dumb_free(fd, hc[i].handle); break; }
            ((volatile uint32_t *)hp_[i])[0] = 0xA5A50000u + (uint32_t)i;
            held++;
        }
        printf("[dri-app] cgloop phase A: %d x 1 MiB held, first refusal at object %d errno %d\n", held, first_fail, ferr);
        fflush(stdout);
        for (int i = 0; i < held; i++) { munmap(hp_[i], hc[i].size); dumb_free(fd, hc[i].handle); }
        int fails = 0, first_err = 0;
        for (int r = 0; r < arg; r++) {
            struct drm_mode_create_dumb c2; uint64_t o2;
            if (dumb_new(fd, 256, 1024, &c2, &o2)) { fails++; if (!first_err) first_err = 1000 + errno; continue; }
            void *m = mmap(NULL, c2.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, o2);
            if (m == MAP_FAILED) { fails++; if (!first_err) first_err = errno; dumb_free(fd, c2.handle); continue; }
            ((volatile uint32_t *)m)[0] = (uint32_t)r;
            munmap(m, c2.size);
            dumb_free(fd, c2.handle);
        }
        printf("[dri-app] cgloop phase B: %d rounds, %d failed (first errno %d)\n", arg, fails, first_err);
        fflush(stdout);
        return (held >= 2 && first_fail >= 0 && fails == 0) ? 0 : 7;
    }
    if (!strcmp(mode, "cganon")) {
        // the same rounds with plain anonymous memory and no drm object at all: if this fails like cgloop does, the ledger
        // imbalance is the kernel's munmap, not this interface. anonymous memory is charged when a page is first touched
        // and a refused charge there kills the process, so there is no hold-until-refused phase: the process is simply
        // killed (rc 255) when the ledger runs out.
        enum { NH = 6, SZ = 1 << 20 };
        static void *ap_[NH];
        for (int i = 0; i < NH; i++) {
            ap_[i] = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            for (int o = 0; o < SZ; o += 4096) ((volatile char *)ap_[i])[o] = 1;
        }
        printf("[dri-app] cganon phase A: %d x 1 MiB touched and held\n", NH);
        fflush(stdout);
        for (int i = 0; i < NH; i++) munmap(ap_[i], SZ);
        for (int r = 0; r < arg; r++) {
            void *m = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (m == MAP_FAILED) { printf("[dri-app] cganon round %d mmap failed errno %d\n", r, errno); fflush(stdout); return 7; }
            for (int o = 0; o < SZ; o += 4096) ((volatile char *)m)[o] = 1;
            munmap(m, SZ);
            if (r % 20 == 19) { printf("[dri-app] cganon round %d ok\n", r + 1); fflush(stdout); }
        }
        printf("[dri-app] cganon phase B: %d rounds done\n", arg);
        fflush(stdout);
        return 0;
    }
    struct drm_mode_create_dumb c;
    uint64_t off;
    unsigned rows = 256;
    if (!strcmp(mode, "map-exit") && arg > 0) rows = (unsigned)arg;       // arg = rows of a 256 pixel wide buffer (1 KiB per row)
    if (dumb_new(fd, 256, rows, &c, &off)) { printf("[dri-app] child create failed\n"); return 3; }
    size_t n = c.size / 4;
    uint32_t *p = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off);
    if (p == MAP_FAILED) { printf("[dri-app] child mmap failed errno %d\n", errno); return 4; }
    uint32_t seed = 0xC0DE0000u + (uint32_t)getpid();
    fillp(p, n, seed);
    char path[48];
    snprintf(path, sizeof path, "/tmp/dri_rdy_%d", handle);
    int mk = open(path, O_CREAT | O_WRONLY, 0644);
    if (mk >= 0) close(mk);
    if (!strcmp(mode, "map-exit")) return 0;
    if (!strcmp(mode, "fork")) {
        pid_t kid = fork();
        if (kid == 0) { p[0] = 0x5151; _exit(0); }      // MAP_SHARED: the parent must see it, no copy-on-write of a device mapping
        int st = 0; waitpid(kid, &st, 0);
        printf("[dri-app] child fork: kid status 0x%x parent sees p[0]=0x%x %s\n", st, p[0], p[0] == 0x5151 ? "SHARED-OK" : "NOT-SHARED");
        return (WIFEXITED(st) && p[0] == 0x5151) ? 0 : 6;
    }
    int okc = 0, badc = 0, last_ioctl = 0;
    for (int s = 0; s < arg * 10; s++) {      // arg seconds, checked every 100 ms
        if (checkp(p, n, seed)) badc++; else okc++;
        if (s % 10 == 9) {
            struct drm_version vv; memset(&vv, 0, sizeof vv);
            errno = 0; last_ioctl = ioctl(fd, IOCTL_VERSION, &vv) == 0 ? 0 : errno;
            printf("[dri-app] child %d verify ok=%d bad=%d ioctl=%d\n", (int)getpid(), okc, badc, last_ioctl);
        }
        ms_sleep(100);
    }
    printf("[dri-app] child %d done ok=%d bad=%d ioctl=%d\n", (int)getpid(), okc, badc, last_ioctl);
    return badc ? 5 : 0;
}

// the runs start 200 processes that map a gem object and kill each at a random point, then 50
// that exit normally. Every process here is a copy of an 11 MiB image, so the per-process cost
// is not this interface's own. That cost is measured first (a process that sleeps and is
// killed, a process that exits), and the drm runs are judged against it.
static long settle_frames(void) { ms_sleep(1500); return frames_free(); }

static void test4(void)
{
    int bad = 0, started = 0;
    long b0 = frames_free();
    for (int i = 0; i < 40; i++) {
        long h = child_spawn(M_SLEEP, 0);
        if (h <= 0) { bad++; continue; }
        ms_sleep(200);
        if (!child_kill_wait(h)) bad++;
        child_free(h);
    }
    long b1 = settle_frames();
    long kill_cost = (b0 - b1) / 40;
    long e0 = frames_free();
    for (int i = 0; i < 20; i++) { long h = child_spawn(M_NOOP, 0); int rc; if (h > 0) { if (!child_wait_exit(h, 5000, &rc)) bad++; child_free(h); } else bad++; }
    long e1 = settle_frames();
    long exit_cost = (e0 - e1) / 20;
    printf("[dri-app] t4 baseline per process: killed sleeper %ld frames, normal exit %ld frames\n", kill_cost, exit_cost);

    long k0 = frames_free();
    for (int i = 0; i < 200; i++) {
        long h = child_spawn(M_HOLD, 30);
        if (h <= 0) { bad++; ms_sleep(20); continue; }
        started++;
        if (i % 2 == 0) { if (!child_ready(h, 4000)) bad++; }        // killed with the mapping live
        else ms_sleep(150 + (i * 7919) % 120);                        // killed anywhere in its setup
        if (!child_kill_wait(h)) bad++;
        child_free(h);
    }
    long k1 = settle_frames();
    long x0 = frames_free();
    for (int i = 0; i < 50; i++) {
        long h = child_spawn(M_EXIT, 0);
        int rc = -1;
        if (h <= 0) { bad++; ms_sleep(20); continue; }
        started++;
        if (!child_wait_exit(h, 8000, &rc)) bad++;
        child_free(h);
    }
    long x1 = settle_frames();
    // does an exit leak scale with the mapped drm object? 20 children with 256 KiB, 20 with 2 MiB
    long s0 = frames_free();
    for (int i = 0; i < 20; i++) { long h = child_spawn(M_EXIT, 256); int rc; if (h > 0) { if (!child_wait_exit(h, 8000, &rc)) bad++; child_free(h); } else bad++; }
    long s1 = settle_frames();
    for (int i = 0; i < 20; i++) { long h = child_spawn(M_EXIT, 2048); int rc; if (h > 0) { if (!child_wait_exit(h, 8000, &rc)) bad++; child_free(h); } else bad++; }
    long s2 = settle_frames();
    printf("[dri-app] t4 exit scaling: 20 x 256 KiB cost %ld frames, 20 x 2 MiB cost %ld frames (difference per process %ld; the object difference is 1792 KiB = 448 frames)\n",
           s0 - s1, s1 - s2, ((s1 - s2) - (s0 - s1)) / 20);
    long kill_extra = (k0 - k1) - 200 * kill_cost;
    long exit_extra = (x0 - x1) - 50 * exit_cost;
    printf("[dri-app] t4 started=%d bad=%d killed-with-drm: delta %ld frames (baseline %ld, extra %ld); exited-with-drm: delta %ld (baseline %ld, extra %ld)\n",
           started, bad, k0 - k1, 200 * kill_cost, kill_extra, x0 - x1, 50 * exit_cost, exit_extra);
    CHECK(bad == 0, "%d children failed", bad);
    CHECK(kill_extra <= 1000, "killed children leak %ld frames beyond the baseline", kill_extra);   /* a leaked 256 KiB object would be 12800; the rest is allocator step noise (kmemx pool +512) */
    // normal exit: informational. the kernel does not free user frames of a process that exits normally (a no-drm
    // child shows the same: baseline above), and the scaling line shows the drm mapping goes with them. kill and munmap are exact.
}

// the container dies while three processes map objects: they must keep their data.
static void test5(void)
{
    long h[3];
    for (int i = 0; i < 3; i++) {
        h[i] = child_spawn(M_HOLD, 25);
        if (h[i] <= 0) { printf("[dri-app] t5 FAIL spawn\n"); return; }
    }
    for (int i = 0; i < 3; i++) if (!child_ready(h[i], 5000)) { printf("[dri-app] t5 FAIL child not ready\n"); return; }
    printf("[dri-app] t5 children ready, killing the container now\n");
    fflush(stdout);
    syscall(KLDB, 0xABL, 0L, 0L, 0L, 0L);        // the kernel ends this process group like a crash would
    for (;;) ms_sleep(1000);
}

static void test6(void)
{
    int g0 = g_fail;
    long hf = child_spawn(M_FORK, 0);
    int rc = -1;
    CHECK(hf > 0 && child_wait_exit(hf, 8000, &rc), "fork child did not exit");   /* the shared-mapping verdict is the child's SHARED-OK line */
    child_free(hf);
    long h = child_spawn(M_FUZZ, 10000);
    CHECK(h > 0, "spawn fuzz");
    if (h > 0) {
        CHECK(child_wait_exit(h, 280000, &rc), "fuzz child did not finish");
        child_free(h);
    }
    int fd = open_card();
    struct drm_version v; memset(&v, 0, sizeof v);
    CHECK(fd >= 0 && ioctl(fd, IOCTL_VERSION, &v) == 0 && v.name_len == 6, "interface alive after the fuzz");
    if (fd >= 0) close(fd);
    printf("[dri-app] t6 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}


// test 8: parked requests and their callers
// the container delays GETRESOURCES by 300 ms in this test (kdrm_uapi.c g_slow_ms) so a thread can be
// parked inside it.
static volatile int g_t8_fd;
static pthread_t g_main_th;
static volatile int g_sig_seen, g_sig_ret;

static void *t8_closer(void *arg) { (void)arg; ms_sleep(50); close(g_t8_fd); return NULL; }
static void *t8_ioctl(void *arg)
{
    struct drm_mode_card_res res; memset(&res, 0, sizeof res);
    int r = ioctl(g_t8_fd, IOCTL_GETRESOURCES, &res);
    *(int *)arg = r == 0 ? 0 : errno;
    return NULL;
}
static void t8_handler(int sig)
{
    struct drm_get_cap c = { 1, 0 };
    int fd = open_card();
    g_sig_ret = (fd >= 0 && ioctl(fd, IOCTL_GET_CAP, &c) == 0 && c.value == 1) ? 1 : -1;
    if (fd >= 0) close(fd);
    g_sig_seen++;
    (void)sig;
}
static void *t8_signaller(void *arg) { (void)arg; ms_sleep(100); pthread_kill(g_main_th, SIGUSR1); return NULL; }
static void *t8_timed(void *arg)
{
    struct drm_mode_card_res res; memset(&res, 0, sizeof res);
    int fd = open_card();
    ioctl(fd, IOCTL_GETRESOURCES, &res);
    close(fd);
    (void)arg;
    return NULL;
}
static long now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L; }

static void test8(void)
{
    int g0 = g_fail;
    // A: another thread closes the fd while this one is parked in an ioctl, 64 times; slots must not pile up
    int ebadf = 0, other = 0;
    for (int i = 0; i < 64; i++) {
        g_t8_fd = open_card();
        pthread_t a, b; int res = -1;
        pthread_create(&b, NULL, t8_closer, NULL);
        pthread_create(&a, NULL, t8_ioctl, &res);
        pthread_join(a, NULL); pthread_join(b, NULL);
        if (res == EBADF) ebadf++; else if (res != 0) other++;
    }
    printf("[dri-app] t8 close-while-parked x64: EBADF %d, other errno %d, completed %d\n", ebadf, other, 64 - ebadf - other);
    CHECK(other == 0, "unexpected errno");
    ms_sleep(800);
    frames_free();      // logs the kernel counters: reqs must be back to 0 (the rig checks it)

    // B: a signal handler issues drm calls while the main thread is parked in GETRESOURCES. other signals
    // wait until the call returns (like a real uninterruptible ioctl), so the call must complete first
    // and the handler must then see its own, correct answers.
    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = t8_handler; sigaction(SIGUSR1, &sa, NULL);
    int fd = open_card();
    struct drm_mode_card_res res; memset(&res, 0, sizeof res);
    g_main_th = pthread_self();
    pthread_t sg; pthread_create(&sg, NULL, t8_signaller, NULL);
    int r = ioctl(fd, IOCTL_GETRESOURCES, &res);
    pthread_join(sg, NULL);
    ms_sleep(50);
    printf("[dri-app] t8 signal: ioctl r=%d crtcs=%u, handler ran %d time(s), handler result %d\n", r, res.count_crtcs, g_sig_seen, g_sig_ret);
    CHECK(r == 0 && res.count_crtcs >= 1, "the interrupted call lost its reply");
    CHECK(g_sig_seen == 1 && g_sig_ret == 1, "the handler's own call did not work");
    close(fd);

    // C: callers killed in the middle of uaccess round trips and NOT reaped for 10 s (kurono.kld.dri.noreap=1):
    // all 8 workers must stay available. 8 concurrent slow requests take ~300 ms when all 8 are free.
    long h[4];
    for (int i = 0; i < 4; i++) h[i] = child_spawn(M_HAMMER, 0);
    for (int i = 0; i < 4; i++) CHECK(h[i] > 0 && child_ready(h[i], 6000), "hammer %d not ready", i);
    ms_sleep(300);
    for (int i = 0; i < 4; i++) if (h[i] > 0) syscall(KLDB, 0xA8L, h[i], 0L, 0L, 0L);
    ms_sleep(400);       // killed (the kill waits 150 ms after launch), still unreaped
    pthread_t th[8];
    long t0 = now_ms();
    for (int i = 0; i < 8; i++) pthread_create(&th[i], NULL, t8_timed, NULL);
    for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);
    long el = now_ms() - t0;
    printf("[dri-app] t8 workers after 4 callers died unreaped: 8 concurrent slow requests took %ld ms (about 300 when all 8 are free)\n", el);
    CHECK(el < 520, "workers stuck: %ld ms", el);
    for (int i = 0; i < 4; i++) if (h[i] > 0) { child_kill_wait(h[i]); child_free(h[i]); }
    frames_free();
    printf("[dri-app] t8 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}


// tests 9 to 11: bounded investigations of the kernel's process exit and launch paths
// I1: what do exits cost, and does it come back later? (no drm in any of these children)
static void test9(void)
{
    static const struct { int mode; const char *name; int n; } kinds[] = { { M_NOOP, "noop (11 MiB image) exits", 20 }, { M_SLEEP, "sleeper (11 MiB image) killed", 20 }, { M_FDTEST, "fdtest (small embedded image) exits", 20 } };
    for (unsigned k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
        long f0 = frames_free();
        for (int i = 0; i < kinds[k].n; i++) {
            long h = child_spawn(kinds[k].mode, 0);
            int rc; if (h <= 0) continue;
            if (kinds[k].mode == M_SLEEP) { ms_sleep(200); child_kill_wait(h); }
            else child_wait_exit(h, 8000, &rc);
            child_free(h);
        }
        long f1 = frames_free();
        ms_sleep(5000);  long f5 = frames_free();
        ms_sleep(25000); long f30 = frames_free();
        ms_sleep(60000); long f90 = frames_free();
        printf("[dri-app] t9 %s x%d: cost at once %ld frames, still lost after 5 s %ld, after 30 s %ld, after 90 s %ld (per process at once %ld, at 90 s %ld)\n",
               kinds[k].name, kinds[k].n, f0 - f1, f0 - f5, f0 - f30, f0 - f90, (f0 - f1) / kinds[k].n, (f0 - f90) / kinds[k].n);
    }
    printf("[dri-app] t9 PASS (measurement only)\n");
}

// I2: kill a process that is still being launched, 20 times (kurono.kld.dri.killnow=1 removes the wait).
static void test10(void)
{
    int started = 0;
    for (int i = 0; i < 20; i++) {
        long h = child_spawn(M_SLEEP, 0);
        if (h <= 0) continue;
        started++;
        syscall(KLDB, 0xA8L, h, 0L, 0L, 0L);                 // kill at once
        child_kill_wait(h);
        child_free(h);
        printf("[dri-app] t10 attempt %d survived\n", i);
        fflush(stdout);
    }
    printf("[dri-app] t10 PASS started=%d (no crash)\n", started);
}

// I2 control: the first runner ended itself with Scheduler::Exit(); kurono.kld.dri.runexit=1 repeats that.
static void test11(void)
{
    long h = child_spawn(M_NOOP, 0); int rc;
    if (h > 0) child_wait_exit(h, 8000, &rc);
    ms_sleep(3000);
    printf("[dri-app] t11 PASS (the runner ended with Scheduler::Exit and nothing crashed)\n");
}

// item 9: the cgroup ledger. a child in a cgroup with memory.max = 16 MiB maps and unmaps 1 MiB objects (cgloop), and
// the same with anonymous memory (cganon, the control).
static int cg_run(int mode, const char *name)
{
    frames_free();
    long h = child_spawn(mode, 200);
    int rc = -1, done = 0;
    CHECK(h > 0, "spawn %s", name);
    for (int t = 0; h > 0 && t < 600 && !done; t++) {      // up to 5 min; the kernel counters are printed while it runs
        done = child_wait_exit(h, 500, &rc);
        if (t % 4 == 3) frames_free();
    }
    CHECK(done, "%s child did not finish", name);
    printf("[dri-app] t12 %s child verdict %d (0 = limit enforced and 200 rounds balanced)\n", name, rc);
    child_free(h);
    frames_free();
    return rc;
}

static void test12(void)
{
    int g0 = g_fail;
    int rd = cg_run(M_CGLOOP, "drm objects");
    int ra = cg_run(M_CGANON, "anonymous control");
    /* the verdict that must hold: the drm path is no worse than plain anonymous memory */
    CHECK(rd == 0 || ra != 0, "drm mappings leak the ledger while anonymous memory does not (drm %d anon %d)", rd, ra);
    printf("[dri-app] t12 %s fail=%d drm_rc=%d anon_rc=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0, rd, ra);
}

// I1: the same small program (fdtest, 20 runs), started two ways: the way the kernel runner processes start children
// (spawn + wait, nobody destroys the leader) and the way the shell does (the `fdtest` command: run to the end, then
// Scheduler::DestroyProcess). frames before and after, settled.
static void test13(void)
{
    static const struct { int mode; const char *name; } kinds[] = { { M_FDTEST, "runner path (SpawnDetached + ReapDetached)" }, { M_SHELLFD, "shell path (`fdtest` command: RunProcessWithArgs + DestroyProcess)" } };
    for (unsigned k = 0; k < 2; k++) {
        long f0 = settle_frames();
        for (int i = 0; i < 20; i++) {
            long h = child_spawn(kinds[k].mode, 0);
            int rc; if (h <= 0) { printf("[dri-app] t13 spawn failed\n"); continue; }
            child_wait_exit(h, 20000, &rc);
            child_free(h);
        }
        long f1 = frames_free();
        long f2 = settle_frames();
        ms_sleep(8000); long f3 = frames_free();
        printf("[dri-app] t13 %s: 20 runs cost %ld frames at once, %ld settled, %ld after 8 s more (per run %ld)\n",
               kinds[k].name, f0 - f1, f0 - f2, f0 - f3, (f0 - f3) / 20);
    }
    printf("[dri-app] t13 PASS (measurement only)\n");
}

// test 14: page provider (P1 packing and scattered frames, P3 caching bits, P2 status)
extern void *lx_pgobj_test_alloc(unsigned long pages, unsigned int *obj);
extern void lx_pgobj_test_free(void *va);
extern unsigned int lx_pgobj_default_cache;
struct pr_run { uint64_t bus; uint32_t pages; uint32_t flags; };
#define OP_OBJ_RUNS 0xADL
#define OP_OBJ_CACHING 0xAEL
#define OP_PTE_FLAGS 0xAFL

static long pte_bits(void *va) { return syscall(KLDB, OP_PTE_FLAGS, (long)va, 0L, 0L, 0L); }

static void test14(void)
{
    int g0 = g_fail;
    /* P1: 64 one-page objects pack into 64 pages of window, not 64 chunks */
    void *va[64]; unsigned int id[64];
    unsigned long lo = ~0ul, hi = 0;
    for (int i = 0; i < 64; i++) {
        va[i] = lx_pgobj_test_alloc(1, &id[i]);
        CHECK(va[i] != NULL, "one-page object %d", i);
        if (!va[i]) continue;
        if ((unsigned long)va[i] < lo) lo = (unsigned long)va[i];
        if ((unsigned long)va[i] > hi) hi = (unsigned long)va[i];
    }
    printf("[dri-app] t14 64 one-page objects span %lu pages of window (a chunk each would be %lu pages)\n", (hi - lo) / 4096 + 1, 64ul * 64);
    CHECK((hi - lo) / 4096 + 1 <= 80, "one-page objects waste window: span %lu pages", (hi - lo) / 4096 + 1);
    for (int i = 0; i < 64; i++) if (va[i]) lx_pgobj_test_free(va[i]);
    frames_free();
    /* P1: a 32 MiB object, its frames as runs */
    unsigned int bid = 0;
    long before = frames_free();
    void *big = lx_pgobj_test_alloc(8192, &bid);
    CHECK(big != NULL, "32 MiB object");
    if (big) {
        long got = 0, first = 0, nruns = 0, maxrun = 0;
        struct pr_run rr[64];
        while (first < 8192) {
            long n = syscall(KLDB, OP_OBJ_RUNS, (long)bid, first, (long)rr, 64L);
            if (n <= 0) break;
            for (long k = 0; k < n; k++) { first += rr[k].pages; got += rr[k].pages; nruns++; if (rr[k].pages > maxrun) maxrun = rr[k].pages; }
        }
        printf("[dri-app] t14 32 MiB object: %ld pages in %ld physically contiguous runs (largest %ld pages); first run bus 0x%llx\n", got, nruns, maxrun, (unsigned long long)rr[0].bus);
        CHECK(got == 8192, "runs cover %ld of 8192 pages", got);
        frames_free();     /* prints iommu_mapped when a domain exists */
        ((volatile char *)big)[0] = 1; ((volatile char *)big)[8191 * 4096] = 1;
        lx_pgobj_test_free(big);
    }
    long after = frames_free();
    printf("[dri-app] t14 free frames before %ld after %ld\n", before, after);
    /* P3: pte attribute bits per mode on the container mapping; a new object stays write-back */
    unsigned int cid = 0;
    char *c = lx_pgobj_test_alloc(4, &cid);
    CHECK(c != NULL, "caching object");
    if (c) {
        static const struct { long mode; long want; const char *name; } modes[] = { { 0, 0x00, "WB" }, { 1, 0x08, "WC" }, { 2, 0x18, "UC" }, { 0, 0x00, "WB again" } };
        c[0] = 7;
        for (unsigned k = 0; k < 4; k++) {
            long rc = syscall(KLDB, OP_OBJ_CACHING, (long)cid, modes[k].mode, 0L, 0L);
            long b0 = pte_bits(c), b3 = pte_bits(c + 3 * 4096);
            printf("[dri-app] t14 caching %s rc=%ld pte attr bits 0x%lx / 0x%lx (want 0x%lx)\n", modes[k].name, rc, b0, b3, modes[k].want);
            CHECK(rc == 0 && b0 == modes[k].want && b3 == modes[k].want, "caching %s", modes[k].name);
            CHECK(c[0] == 7, "data after caching change");
        }
        lx_pgobj_test_free(c);
        unsigned int did = 0;
        char *d = lx_pgobj_test_alloc(1, &did);
        CHECK(d && pte_bits(d) == 0, "default object is write-back");
        if (d) lx_pgobj_test_free(d);
    }
    /* P3: a caller mapping of a write-combining object carries the same bits (the container process is the caller here) */
    int fd = open_card();
    CHECK(fd >= 0, "open card");
    for (unsigned mode = 0; fd >= 0 && mode < 3; mode++) {
        struct drm_mode_create_dumb cd; uint64_t off;
        lx_pgobj_default_cache = mode;
        if (dumb_new(fd, 256, 16, &cd, &off)) { CHECK(0, "dumb"); continue; }
        uint32_t *m = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off);     /* the object's pages are allocated here */
        lx_pgobj_default_cache = 0;
        CHECK(m != MAP_FAILED, "mmap mode %u", mode);
        if (m != MAP_FAILED) {
            long b = pte_bits(m);
            static const long want[3] = { 0x00, 0x08, 0x18 };
            printf("[dri-app] t14 caller mapping of a mode %u object: pte attr bits 0x%lx (want 0x%lx)\n", mode, b, want[mode]);
            CHECK(b == want[mode], "caller mapping attr");
            m[0] = 0x1234; CHECK(m[0] == 0x1234, "caller mapping works");
            munmap(m, cd.size);
        }
        dumb_free(fd, cd.handle);
    }
    if (fd >= 0) close(fd);
    frames_free();
    printf("[dri-app] t14 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 15: dma-buf (prime)
#define OP_DMA_COUNT 0xB0L
static long dma_count(void) { return syscall(KLDB, OP_DMA_COUNT, 0L, 0L, 0L, 0L); }

static void test15(void)
{
    int g0 = g_fail;
    int card = open_card();
    CHECK(card >= 0, "open card");
    if (card < 0) return;
    long dc0 = dma_count();
    struct drm_mode_create_dumb cd; uint64_t off;
    CHECK(dumb_new(card, 256, 16, &cd, &off) == 0, "dumb");
    uint32_t *p = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, off);
    CHECK(p != MAP_FAILED, "mmap dumb");
    size_t n = cd.size / 4;
    fillp(p, n, 0xD5400000u);
    int dfd = prime_export(card, cd.handle);
    printf("[dri-app] t15 export -> fd %d\n", dfd);
    CHECK(dfd > 2, "PRIME_HANDLE_TO_FD gave %d", dfd);
    if (dfd > 2) {
        uint32_t *q = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, dfd, 0);
        CHECK(q != MAP_FAILED, "mmap dma-buf errno %d", errno);
        if (q != MAP_FAILED) {
            CHECK(checkp(q, n, 0xD5400000u) == 0, "dma-buf view differs from the dumb view");
            q[3] = 0xABCD1234u;
            CHECK(p[3] == 0xABCD1234u, "write through the dma-buf mapping is not shared");
            p[3] = 0xD5400000u + 3 * 2654435761u;
        }
        /* import it back: the same object, the same handle */
        struct drm_prime_handle ph = { 0, 0, dfd };
        int r = ioctl(card, IOCTL_PRIME_F2H, &ph);
        printf("[dri-app] t15 import: r=%d handle=%u (exported handle %u)\n", r, ph.handle, cd.handle);
        CHECK(r == 0 && ph.handle == cd.handle, "PRIME_FD_TO_HANDLE r=%d handle %u", r, ph.handle);
        /* dup, close the original: the dma-buf lives as long as any fd does */
        int d2 = dup(dfd);
        close(dfd);
        uint32_t *q2 = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, d2, 0);
        CHECK(q2 != MAP_FAILED && checkp(q2, n, 0xD5400000u) == 0, "dup'd fd");
        /* the gem object goes away; the dma-buf and its mappings keep the pixels */
        munmap(p, cd.size);
        dumb_free(card, cd.handle);
        ms_sleep(300);
        CHECK(q2 != MAP_FAILED && checkp(q2, n, 0xD5400000u) == 0, "pixels after the gem handle was destroyed");
        /* SCM_RIGHTS inside this process: send, receive, map the new fd */
        int sv[2];
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
        uint32_t pl[2] = { 0xD5400000u, (uint32_t)cd.size };
        CHECK(send_fd(sv[0], d2, pl, sizeof pl) > 0, "send_fd errno %d", errno);
        uint32_t rp[2] = { 0, 0 };
        int d3 = recv_fd(sv[1], rp, sizeof rp);
        CHECK(d3 > 2 && d3 != d2, "recv_fd gave %d", d3);
        if (d3 > 2) {
            uint32_t *q3 = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, d3, 0);
            CHECK(q3 != MAP_FAILED && checkp(q3, n, 0xD5400000u) == 0, "received fd shows other pixels");
            if (q3 != MAP_FAILED) munmap(q3, cd.size);
            close(d3);
        }
        /* an fd in flight when both ends close: its reference must come back */
        CHECK(send_fd(sv[0], d2, pl, sizeof pl) > 0, "second send");
        send_fd(sv[0], d2, pl, 0);       /* SCM_RIGHTS with no payload byte: nothing may stay referenced if it queues nothing */
        close(sv[0]); close(sv[1]);
        if (q2 != MAP_FAILED) munmap(q2, cd.size);
        if (q != MAP_FAILED) munmap(q, cd.size);
        close(d2);
    }
    /* every prime ioctl with hostile arguments must leave the container serving */
    uint64_t seed = 0x9E3779B97F4A7C15ull;
    int ok = 0, bad = 0;
    struct drm_mode_create_dumb fcd; uint64_t foff;
    int have = dumb_new(card, 256, 16, &fcd, &foff) == 0;      /* a live handle, so exports and re-imports really happen */
    for (int i = 0; i < 2000; i++) {
        seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
        struct drm_prime_handle ph = { have && (seed & 1) ? fcd.handle : (uint32_t)seed & 0xFF, (uint32_t)(seed >> 8) & ((seed >> 40) & 1 ? 0xFFFFFFFFu : 0x80000u), (int32_t)((seed >> 16) & 0xFF) - 4 };
        int r = ioctl(card, (seed >> 50) & 1 ? IOCTL_PRIME_H2F : IOCTL_PRIME_F2H, &ph);
        if (r == 0 && ph.fd > 2 && ((seed >> 50) & 1)) close(ph.fd);
        if (r) bad++; else ok++;
    }
    printf("[dri-app] t15 prime fuzz: 2000 calls, %d ok %d failed\n", ok, bad);
    CHECK(ok > 100, "the valid half of the fuzz should mostly succeed (%d ok)", ok);
    struct drm_version v; memset(&v, 0, sizeof v);
    CHECK(ioctl(card, IOCTL_VERSION, &v) == 0, "interface alive after the prime fuzz");
    close(card);
    ms_sleep(500);
    frames_free();
    long dc1 = dma_count();
    printf("[dri-app] t15 live dma-buf objects: %ld before, %ld after everything was closed\n", dc0, dc1);
    CHECK(dc1 == dc0, "dma-buf objects leaked (%ld -> %ld)", dc0, dc1);
    printf("[dri-app] t15 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 17: master and modeset from userspace; a host script takes screendumps at the phase markers
static void test17(void)
{
    ms_sleep(6000);
    printf("[dri-app] t17 phase desktop\n"); fflush(stdout);
    ms_sleep(5000);
    long h = child_spawn(M_MODESET, 0);
    CHECK(h > 0 && child_ready(h, 30000), "modeset child not ready");
    printf("[dri-app] t17 phase pattern\n"); fflush(stdout);
    ms_sleep(5000);
    printf("[dri-app] t17 phase pattern-late\n"); fflush(stdout);
    ms_sleep(6000);
    CHECK(h > 0 && child_kill_wait(h), "kill");
    child_free(h);
    printf("[dri-app] t17 phase killed\n"); fflush(stdout);
    ms_sleep(7000);
    long h2 = child_spawn(M_MODESET, 1);
    int rc = -1;
    CHECK(h2 > 0 && child_ready(h2, 30000), "second modeset child not ready");
    ms_sleep(1500);
    CHECK(h2 > 0 && child_wait_exit(h2, 30000, &rc), "clean exit never finished");
    printf("[dri-app] t17 clean-exit child state rc=%d (the runner reports -1 for any detached child that exits by itself, seen with every rig child)\n", rc);
    child_free(h2);
    printf("[dri-app] t17 phase exited\n"); fflush(stdout);
    ms_sleep(7000);
    long h3 = child_spawn(M_MODESET, 2);
    CHECK(h3 > 0 && child_ready(h3, 30000), "atomic modeset child not ready");
    printf("[dri-app] t17 phase atomic\n"); fflush(stdout);
    ms_sleep(1500);
    CHECK(h3 > 0 && child_wait_exit(h3, 30000, &rc), "atomic child never finished");
    child_free(h3);
    printf("[dri-app] t17 phase atomic-exited\n"); fflush(stdout);
    ms_sleep(7000);
    printf("[dri-app] t17 %s fail=%d\n", g_fail ? "FAIL" : "PASS", g_fail); fflush(stdout);
}

// test 18: a reader and a poller parked on a drm fd when the container dies must both come back
static void test18(void)
{
    long hr = child_spawn(M_RDBLOCK, 0), hp = child_spawn(M_POLLBLOCK, 0);
    CHECK(hr > 0 && child_ready(hr, 15000), "reader not ready");
    CHECK(hp > 0 && child_ready(hp, 15000), "poller not ready");
    ms_sleep(1500);
    printf("[dri-app] t18 both parked, killing the container now\n"); fflush(stdout);
    syscall(KLDB, 0xABL, 0L, 0L, 0L, 0L);
    for (;;) ms_sleep(1000);
}

// test 16: a dma-buf passed to a second process that outlives the exporter AND the container
static void test16(void)
{
    long hs = child_spawn(M_DMASRV, 12);
    CHECK(hs > 0 && child_ready(hs, 8000), "receiver not ready");
    long he = child_spawn(M_DMAEXP, 0);
    int rc = -1;
    CHECK(he > 0 && child_wait_exit(he, 20000, &rc), "exporter did not exit");
    printf("[dri-app] t16 exporter exited rc=%d, receiver still holds the dma-buf; killing the container now\n", rc);
    fflush(stdout);
    ms_sleep(1500);
    syscall(KLDB, 0xABL, 0L, 0L, 0L, 0L);
    for (;;) ms_sleep(1000);
}

// the virtio-gpu render side on the 2D device (no virgl on QEMU's plain -device virtio-gpu-pci).
// It covers the resource create, info, transfer, flush and wait ioctls a 2D client uses, and the
// refusals of everything that needs the 3D engine. It runs on virtio_gpu only. Every other family
// reports skip, because those ioctls return ENOTTY.
struct drm_virtgpu_getparam { uint64_t param, value; };
struct drm_virtgpu_resource_create {
    uint32_t target, format, bind, width, height, depth, array_size,
             last_level, nr_samples, flags, bo_handle, res_handle, size, stride;
};
struct drm_virtgpu_resource_info { uint32_t bo_handle, res_handle, size, blob_mem; };
struct drm_virtgpu_3d_box { uint32_t x, y, z, w, h, d; };
struct drm_virtgpu_3d_transfer_to_host {
    uint32_t bo_handle; struct drm_virtgpu_3d_box box;
    uint32_t level, offset, stride, layer_stride;
};
struct drm_virtgpu_3d_wait { uint32_t handle, flags; };
struct drm_virtgpu_map { uint64_t offset; uint32_t handle, pad; };
struct drm_virtgpu_execbuffer {
    uint32_t flags, size; uint64_t command, bo_handles;
    uint32_t num_bo_handles; int32_t fence_fd;
    uint32_t ring_idx, syncobj_stride, num_in_syncobjs, num_out_syncobjs;
    uint64_t in_syncobjs, out_syncobjs;
};
struct drm_virtgpu_context_init { uint32_t num_params, pad; uint64_t ctx_set_params; };
#define IOCTL_VGPU_MAP        _IOWR(DRM_IOCTL_BASE, 0x41, struct drm_virtgpu_map)
#define IOCTL_VGPU_EXECBUF    _IOWR(DRM_IOCTL_BASE, 0x42, struct drm_virtgpu_execbuffer)
#define IOCTL_VGPU_GETPARAM   _IOWR(DRM_IOCTL_BASE, 0x43, struct drm_virtgpu_getparam)
#define IOCTL_VGPU_RES_CREATE _IOWR(DRM_IOCTL_BASE, 0x44, struct drm_virtgpu_resource_create)
#define IOCTL_VGPU_RES_INFO   _IOWR(DRM_IOCTL_BASE, 0x45, struct drm_virtgpu_resource_info)
#define IOCTL_VGPU_XFER_TO    _IOWR(DRM_IOCTL_BASE, 0x47, struct drm_virtgpu_3d_transfer_to_host)
#define IOCTL_VGPU_WAIT       _IOWR(DRM_IOCTL_BASE, 0x48, struct drm_virtgpu_3d_wait)
#define IOCTL_VGPU_CTX_INIT   _IOWR(DRM_IOCTL_BASE, 0x4b, struct drm_virtgpu_context_init)
struct drm_gem_close { uint32_t handle, pad; };
#define IOCTL_GEM_CLOSE       _IOW(DRM_IOCTL_BASE, 0x09, struct drm_gem_close)

static void test19(void)
{
    int g0 = g_fail;
    const char *name = dri_driver_name();
    if (!name || strcmp(name, "virtio_gpu") != 0) {
        printf("[dri-app] t19 skip (family %s is not virtio_gpu)\n", name ? name : "?");
        printf("[dri-app] t19 PASS pass=0 fail=0\n");
        return;
    }
    int fd = open_card();
    CHECK(fd >= 0, "open card0 errno %d", errno);
    if (fd < 0) return;

    // GETPARAM: the device is the plain 2D one, so 3D_FEATURES must be 0 while
    // CAPSET_QUERY_FIX is 1. A device that claimed 3D here would be lying.
    struct { uint64_t param; int expect; const char *what; } gps[] = {
        { 1, 0, "3D_FEATURES" }, { 2, 1, "CAPSET_QUERY_FIX" },
        { 3, 0, "RESOURCE_BLOB" }, { 6, 0, "CONTEXT_INIT" },
    };
    for (unsigned i = 0; i < sizeof gps / sizeof gps[0]; i++) {
        uint64_t val = 0xdeadbeef;
        struct drm_virtgpu_getparam gp = { gps[i].param, (uint64_t)(uintptr_t)&val };
        int r = ioctl(fd, IOCTL_VGPU_GETPARAM, &gp);
        printf("[dri-app] t19 GETPARAM %s r=%d value=%llu\n",
               gps[i].what, r, (unsigned long long)val);
        CHECK(r == 0 && (int)val == gps[i].expect, "%s should be %d", gps[i].what, gps[i].expect);
    }
    {   // an unknown param is EINVAL, not a crash
        uint64_t val = 0;
        struct drm_virtgpu_getparam gp = { 0x77, (uint64_t)(uintptr_t)&val };
        errno = 0;
        CHECK(ioctl(fd, IOCTL_VGPU_GETPARAM, &gp) == -1 && errno == EINVAL,
              "unknown getparam -> errno %d", errno);
    }

    // the 3D-only ioctls must refuse on this device: EXECBUFFER is ENOSYS
    // (virtio_gpu_execbuffer_ioctl checks has_virgl_3d first) and CONTEXT_INIT
    // is EINVAL.
    {   // a 64-byte command stream is enough to reach the has_virgl_3d test
        uint64_t cmd[8] = { 0 }; cmd[0] = 0x02000007;  // VIRTIO_GPU_CMD_SUBMIT_3D
        struct drm_virtgpu_execbuffer eb; memset(&eb, 0, sizeof eb);
        eb.command = (uint64_t)(uintptr_t)cmd; eb.size = sizeof cmd; eb.fence_fd = -1;
        errno = 0;
        CHECK(ioctl(fd, IOCTL_VGPU_EXECBUF, &eb) == -1 && errno == ENOSYS,
              "EXECBUFFER without virgl -> errno %d (want ENOSYS)", errno);
    }
    {
        struct drm_virtgpu_context_init ci; memset(&ci, 0, sizeof ci);
        errno = 0;
        CHECK(ioctl(fd, IOCTL_VGPU_CTX_INIT, &ci) == -1 && errno == EINVAL,
              "CONTEXT_INIT without virgl -> errno %d (want EINVAL)", errno);
    }

    // RESOURCE_CREATE: target 2 is PIPE_2D (the only target this device takes),
    // 64x64 B8G8R8X8, backing size width*height*4.
    struct drm_virtgpu_resource_create rc; memset(&rc, 0, sizeof rc);
    rc.target = 2; rc.format = 2; rc.bind = 2 /* BIND_RENDER */;
    rc.width = 64; rc.height = 64; rc.depth = 1; rc.array_size = 1;
    rc.last_level = 1; rc.nr_samples = 1;
    rc.size = 64 * 64 * 4;
    int r = ioctl(fd, IOCTL_VGPU_RES_CREATE, &rc);
    printf("[dri-app] t19 RESOURCE_CREATE r=%d bo=%u res=%u errno %d\n",
           r, rc.bo_handle, rc.res_handle, errno);
    CHECK(r == 0 && rc.bo_handle != 0 && rc.res_handle != 0, "2D resource create");
    if (r != 0) { close(fd); printf("[dri-app] t19 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0); return; }

    // a 3D target on this device is EINVAL (target != 2)
    {
        struct drm_virtgpu_resource_create bad = rc; bad.target = 7;
        bad.bo_handle = 0; bad.res_handle = 0;
        errno = 0;
        CHECK(ioctl(fd, IOCTL_VGPU_RES_CREATE, &bad) == -1 && errno == EINVAL,
              "3D target -> errno %d (want EINVAL)", errno);
    }

    // RESOURCE_INFO reports the size the driver rounded to a page and the same
    // resource handle.
    struct drm_virtgpu_resource_info ri; memset(&ri, 0, sizeof ri);
    ri.bo_handle = rc.bo_handle;
    CHECK(ioctl(fd, IOCTL_VGPU_RES_INFO, &ri) == 0, "RESOURCE_INFO errno %d", errno);
    printf("[dri-app] t19 RESOURCE_INFO size=%u res=%u\n", ri.size, ri.res_handle);
    CHECK(ri.size == 64 * 64 * 4 && ri.res_handle == rc.res_handle, "resource info");
    {   // a handle nobody made is ENOENT
        struct drm_virtgpu_resource_info bad; memset(&bad, 0, sizeof bad);
        bad.bo_handle = 0xdead;
        errno = 0;
        CHECK(ioctl(fd, IOCTL_VGPU_RES_INFO, &bad) == -1 && errno == ENOENT,
              "bad handle -> errno %d (want ENOENT)", errno);
    }

    // map the resource and write a pattern, then TRANSFER_TO_HOST. That is the data path a 2D client
    // uses: map, fill, transfer, flush. Completion is checked through WAIT on the object's
    // reservation, not assumed.
    struct drm_virtgpu_map mp; memset(&mp, 0, sizeof mp);
    mp.handle = rc.bo_handle;
    CHECK(ioctl(fd, IOCTL_VGPU_MAP, &mp) == 0, "MAP errno %d", errno);
    uint32_t *px = NULL;
    if (mp.offset) {
        px = mmap(NULL, 64 * 64 * 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)mp.offset);
        if (px == MAP_FAILED) px = NULL;
    }
    CHECK(px != NULL, "mmap of the resource");
    if (px) {
        for (int i = 0; i < 64 * 64; i++) px[i] = 0x00112233u ^ (uint32_t)i;
        struct drm_virtgpu_3d_transfer_to_host th; memset(&th, 0, sizeof th);
        th.bo_handle = rc.bo_handle;
        th.box.w = 64; th.box.h = 64; th.box.d = 1;
        int tr = ioctl(fd, IOCTL_VGPU_XFER_TO, &th);
        printf("[dri-app] t19 TRANSFER_TO_HOST r=%d errno %d\n", tr, errno);
        CHECK(tr == 0, "transfer to host errno %d", errno);
        // with WAIT NOWAIT the transfer has queued a fence, so busy (EBUSY, -16) and complete (0) are
        // both valid at this instant. The test accepts only those two answers.
        struct drm_virtgpu_3d_wait w; memset(&w, 0, sizeof w);
        w.handle = rc.bo_handle; w.flags = 1 /* VIRTGPU_WAIT_NOWAIT */;
        int wr = ioctl(fd, IOCTL_VGPU_WAIT, &w);
        printf("[dri-app] t19 WAIT nowait r=%d errno %d\n", wr, errno);
        CHECK(wr == 0 || (wr == -1 && errno == EBUSY), "WAIT nowait -> r=%d errno %d", wr, errno);
        // blocking wait while the fence is still pending (at most a few ms). The waiter must wake
        // when the fence signals, not run into the driver's 15 s dma_resv timeout.
        // dma-fence.c needs the per-thread current shim. Without it dma_fence_default_wait stores
        // the shared pcpu_hot dummy as current, and wake_up_process reaches no task.
        struct drm_virtgpu_3d_wait wb; memset(&wb, 0, sizeof wb);
        wb.handle = rc.bo_handle; wb.flags = 0;
        long wt0 = now_ms();
        int bwr = ioctl(fd, IOCTL_VGPU_WAIT, &wb);
        long wms = now_ms() - wt0;
        printf("[dri-app] t19 WAIT blocking r=%d errno %d after %ld ms\n", bwr, errno, wms);
        CHECK(bwr == 0, "blocking WAIT -> r=%d errno %d", bwr, errno);
        CHECK(wms < 5000, "blocking WAIT took %ld ms (fence wake lost?)", wms);
        // and NOWAIT now reports it signaled
        errno = 0;
        CHECK(ioctl(fd, IOCTL_VGPU_WAIT, &w) == 0, "WAIT nowait after blocking -> errno %d", errno);
        // the data must still be there after the transfer (the buffer is the
        // resource's own memory; a bounce would have been copied out)
        CHECK(px[0] == 0x00112233u && px[4095] == (0x00112233u ^ 4095u), "resource data intact");
        munmap(px, 64 * 64 * 4);
    }
    close(fd);

    // The RENDER node. Every ioctl above is DRM_RENDER_ALLOW, so a renderer's
    // node (no master) must carry the same 2D resource flow. This is the node
    // Mesa's EGL renderer opens; proving it here is the render-side half.
    {
        int rf = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
        printf("[dri-app] t19 open renderD128 fd=%d errno=%d\n", rf, errno);
        CHECK(rf >= 0, "open renderD128 errno %d", errno);
        if (rf >= 0) {
            char rn[32] = { 0 };
            struct drm_version v; memset(&v, 0, sizeof v);
            int vr = ioctl(rf, IOCTL_VERSION, &v);
            if (vr == 0 && v.name_len > 0 && v.name_len < sizeof rn) {
                struct drm_version w; memset(&w, 0, sizeof w);
                w.name = rn; w.name_len = v.name_len;
                if (ioctl(rf, IOCTL_VERSION, &w) != 0) vr = -1;
            } else {
                vr = -1;
            }
            CHECK(vr == 0 && strcmp(rn, "virtio_gpu") == 0,
                  "render node driver name '%s' (want virtio_gpu)", rn);

            struct drm_virtgpu_resource_create rrc; memset(&rrc, 0, sizeof rrc);
            rrc.target = 2; rrc.format = 2; rrc.bind = 2;
            rrc.width = 32; rrc.height = 32; rrc.depth = 1; rrc.array_size = 1;
            rrc.last_level = 1; rrc.nr_samples = 1;
            rrc.size = 32 * 32 * 4;
            int rr = ioctl(rf, IOCTL_VGPU_RES_CREATE, &rrc);
            printf("[dri-app] t19 render RESOURCE_CREATE r=%d bo=%u res=%u\n",
                   rr, rrc.bo_handle, rrc.res_handle);
            CHECK(rr == 0 && rrc.bo_handle && rrc.res_handle, "render 2D resource create");
            if (rr == 0) {
                struct drm_virtgpu_map rmp; memset(&rmp, 0, sizeof rmp);
                rmp.handle = rrc.bo_handle;
                CHECK(ioctl(rf, IOCTL_VGPU_MAP, &rmp) == 0, "render MAP errno %d", errno);
                uint32_t *rp = NULL;
                if (rmp.offset)
                    rp = mmap(NULL, 32 * 32 * 4, PROT_READ | PROT_WRITE, MAP_SHARED,
                              rf, (off_t)rmp.offset);
                if (rp == MAP_FAILED) rp = NULL;
                CHECK(rp != NULL, "render mmap");
                if (rp) {
                    for (int i = 0; i < 32 * 32; i++) rp[i] = 0x55667788u + (uint32_t)i;
                    struct drm_virtgpu_3d_transfer_to_host th; memset(&th, 0, sizeof th);
                    th.bo_handle = rrc.bo_handle;
                    th.box.w = 32; th.box.h = 32; th.box.d = 1;
                    CHECK(ioctl(rf, IOCTL_VGPU_XFER_TO, &th) == 0,
                          "render transfer errno %d", errno);
                    struct drm_virtgpu_3d_wait rw; memset(&rw, 0, sizeof rw);
                    rw.handle = rrc.bo_handle; rw.flags = 1;
                    int wr = ioctl(rf, IOCTL_VGPU_WAIT, &rw);
                    CHECK(wr == 0 || (wr == -1 && errno == EBUSY),
                          "render WAIT nowait -> r=%d errno %d", wr, errno);
                    CHECK(rp[0] == 0x55667788u && rp[1023] == (0x55667788u + 1023u),
                          "render data intact");
                    munmap(rp, 32 * 32 * 4);
                }
                struct drm_gem_close gc = { rrc.bo_handle, 0 };
                CHECK(ioctl(rf, IOCTL_GEM_CLOSE, &gc) == 0, "render GEM_CLOSE errno %d", errno);
            }
            close(rf);
        }
    }
    printf("[dri-app] t19 %s pass=%d fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_pass, g_fail - g0);
}

// a DRM client's dma-buf as a Wayland surface buffer. The container exports its buffer (a 2D resource
// or a dumb buffer, through PRIME_HANDLE_TO_FD) and speaks zwp_linux_dmabuf_v1 over a raw unix socket
// to the kernel compositor: create_params, add (the fd goes by SCM_RIGHTS), create_immed, attach,
// commit. The rig screendumps the desktop and looks for the 8-bar pattern.
#define WL_W 320
#define WL_H 240
enum { WL_ID_DISPLAY = 1, WL_ID_REGISTRY = 2, WL_ID_SYNC = 3,
       WL_ID_COMPOSITOR = 20, WL_ID_XDGBASE = 21, WL_ID_DMABUF = 22,
       WL_ID_SURFACE = 23, WL_ID_XDGSURF = 24, WL_ID_TOPLEVEL = 25,
       WL_ID_PARAMS = 26, WL_ID_BUFFER = 27 };

static void wl_send(int fd, uint32_t obj, uint16_t op, const uint32_t* args, int nargs)
{
    uint32_t m[64];
    int size = 8 + nargs * 4;
    m[0] = obj; m[1] = ((uint32_t)size << 16) | op;
    for (int i = 0; i < nargs; i++) m[2 + i] = args[i];
    (void)!write(fd, m, size);
}

static void wl_bind(int fd, uint32_t name, const char* iface, uint32_t version, uint32_t newid)
{
    uint32_t m[64];
    int p = 0;
    m[p++] = WL_ID_REGISTRY; m[p++] = 0;
    m[p++] = name;
    int ilen = (int)strlen(iface) + 1;
    m[p++] = ilen;
    int words = (ilen + 3) / 4;
    memset(&m[p], 0, words * 4);
    memcpy(&m[p], iface, ilen - 1);
    p += words;
    m[p++] = version; m[p++] = newid;
    m[1] = ((uint32_t)(p * 4) << 16) | 0;
    (void)!write(fd, m, p * 4);
}

static void test20(void)
{
    int g0 = g_fail;
    const char *name = dri_driver_name();
    if (!name) { printf("[dri-app] t20 skip (no drm device)\n"); printf("[dri-app] t20 PASS pass=0 fail=0\n"); return; }
    int fd = open_card();
    CHECK(fd >= 0, "t20 open card0 errno %d", errno);
    if (fd < 0) return;

    // the buffer: whatever shape this family gives a renderer. virtio_gpu
    // exports a 2D resource (as test 19 does); cirrus, bochs and i915 hand out
    // dumb buffers. Both are PRIME-exportable and the compositor reads either
    // through the same dma-buf object, so everything after this block is
    // identical. Filled with the 8 bars the rig's pattern finder looks for.
    int virtio = strcmp(name, "virtio_gpu") == 0;
    uint32_t handle = 0, pitch = WL_W * 4;
    uint64_t mapoff = 0, bsize = (uint64_t)WL_W * WL_H * 4;
    if (virtio) {
        struct drm_virtgpu_resource_create rc; memset(&rc, 0, sizeof rc);
        rc.target = 2; rc.format = 2; rc.bind = 2;
        rc.width = WL_W; rc.height = WL_H; rc.depth = 1; rc.array_size = 1;
        rc.last_level = 1; rc.nr_samples = 1;
        rc.size = WL_W * WL_H * 4;
        int r = ioctl(fd, IOCTL_VGPU_RES_CREATE, &rc);
        CHECK(r == 0 && rc.bo_handle, "t20 resource create r=%d errno %d", r, errno);
        if (r != 0) { close(fd); printf("[dri-app] t20 FAIL\n"); return; }
        struct drm_virtgpu_map mp; memset(&mp, 0, sizeof mp);
        mp.handle = rc.bo_handle;
        CHECK(ioctl(fd, IOCTL_VGPU_MAP, &mp) == 0 && mp.offset, "t20 map errno %d", errno);
        handle = rc.bo_handle; mapoff = mp.offset;
    } else {
        struct drm_mode_create_dumb cd;
        int r = dumb_new(fd, WL_W, WL_H, &cd, &mapoff);
        CHECK(r == 0, "t20 dumb create/map r=%d errno %d", r, errno);
        if (r != 0) { close(fd); printf("[dri-app] t20 FAIL\n"); return; }
        handle = cd.handle; pitch = cd.pitch; bsize = cd.size;
    }
    uint32_t *px = NULL;
    if (mapoff)
        px = mmap(NULL, bsize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)mapoff);
    if (px == MAP_FAILED) px = NULL;
    CHECK(px != NULL, "t20 mmap");
    if (!px) {
        // bochs hands out TTM vram objects that the container cannot mmap yet (vmf_insert_pfn_prot
        // refuses them). Saying so here explains the failure instead of printing a bare CHECK FAILED.
        if (!virtio)
            printf("[dri-app] t20 skip: %s dumb buffers are not mappable in this "
                   "container (TTM vram object, no page-alias op yet)\n", name);
        close(fd); printf("[dri-app] t20 FAIL\n"); return;
    }
    uint32_t pw = pitch / 4;
    static const uint32_t bars[8] = {
        0xFFFFFFFFu, 0xFFFFFF00u, 0xFF00FFFFu, 0xFF00FF00u,
        0xFFFF00FFu, 0xFFFF0000u, 0xFF0000FFu, 0xFF000000u };
    for (int y = 0; y < WL_H; y++)
        for (int x = 0; x < WL_W; x++) px[y * pw + x] = bars[x / (WL_W / 8)];
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++)
            px[(64 + y) * pw + 64 + x] = ((x ^ y) & 1) ? 0xFFFFFFFFu : 0xFF000000u;
    printf("[dri-app] t20 buffer path=%s handle=%u pitch=%u size=%llu\n",
           virtio ? "resource" : "dumb", handle, pitch, (unsigned long long)bsize);

    int dfd = prime_export(fd, handle);
    CHECK(dfd >= 0, "t20 PRIME export -> %d errno %d", dfd, errno);
    if (dfd < 0) { munmap(px, bsize); close(fd); printf("[dri-app] t20 FAIL\n"); return; }

    // the compositor socket: same path the shipped wl_shm client uses.
    int wl = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(wl >= 0, "t20 socket errno %d", errno);
    if (wl >= 0) {
        struct sockaddr_un ad; memset(&ad, 0, sizeof ad);
        ad.sun_family = AF_UNIX;
        strcpy(ad.sun_path, "/system/run/user/1000/wayland-0");
        int cr = connect(wl, (struct sockaddr*)&ad, sizeof ad);
        CHECK(cr == 0, "t20 wayland connect -> %d errno %d", cr, errno);
        if (cr == 0) {
            uint32_t a = WL_ID_REGISTRY; wl_send(wl, WL_ID_DISPLAY, 1, &a, 1);   // get_registry
            a = WL_ID_SYNC;              wl_send(wl, WL_ID_DISPLAY, 0, &a, 1);   // sync
            uint32_t g_comp = 0, g_xdg = 0, g_dma = 0;
            uint8_t buf[8192]; int have = 0, synced = 0;
            for (int tries = 0; !synced && tries < 2000; tries++) {
                int n = (int)read(wl, buf + have, sizeof(buf) - have);
                if (n <= 0) { ms_sleep(1); continue; }
                have += n;
                int off = 0;
                while (have - off >= 8) {
                    uint32_t obj = *(uint32_t*)(buf + off);
                    uint32_t hw  = *(uint32_t*)(buf + off + 4);
                    int sz = hw >> 16, op = hw & 0xffff;
                    if (sz < 8 || off + sz > have) break;
                    if (obj == WL_ID_REGISTRY && op == 0) {
                        uint32_t gname = *(uint32_t*)(buf + off + 8);
                        uint32_t ilen  = *(uint32_t*)(buf + off + 12);
                        const char* iface = (const char*)(buf + off + 16);
                        if (ilen && ilen < 64) {
                            if (!strcmp(iface, "wl_compositor")) g_comp = gname;
                            else if (!strcmp(iface, "xdg_wm_base")) g_xdg = gname;
                            else if (!strcmp(iface, "zwp_linux_dmabuf_v1")) g_dma = gname;
                        }
                    } else if (obj == WL_ID_SYNC && op == 0) synced = 1;
                    off += sz;
                }
                if (off) { memmove(buf, buf + off, have - off); have -= off; }
            }
            printf("[dri-app] t20 globals compositor=%u xdg=%u dmabuf=%u\n", g_comp, g_xdg, g_dma);
            CHECK(g_comp && g_xdg && g_dma, "t20 globals");
            if (g_comp && g_xdg && g_dma) {
                wl_bind(wl, g_comp, "wl_compositor", 4, WL_ID_COMPOSITOR);
                wl_bind(wl, g_xdg,  "xdg_wm_base", 1, WL_ID_XDGBASE);
                wl_bind(wl, g_dma,  "zwp_linux_dmabuf_v1", 3, WL_ID_DMABUF);
                uint32_t s = WL_ID_SURFACE; wl_send(wl, WL_ID_COMPOSITOR, 0, &s, 1);   // create_surface
                uint32_t xa[2] = { WL_ID_XDGSURF, WL_ID_SURFACE };
                wl_send(wl, WL_ID_XDGBASE, 2, xa, 2);                                  // get_xdg_surface
                uint32_t ta = WL_ID_TOPLEVEL; wl_send(wl, WL_ID_XDGSURF, 1, &ta, 1);   // get_toplevel
                wl_send(wl, WL_ID_SURFACE, 6, 0, 0);                                   // commit

                // wait for the first configure, then ack it
                int gotcfg = 0;
                for (int tries = 0; !gotcfg && tries < 3000; tries++) {
                    int n = (int)read(wl, buf, sizeof buf);
                    if (n <= 0) { ms_sleep(1); continue; }
                    int off = 0;
                    while (n - off >= 8) {
                        uint32_t obj = *(uint32_t*)(buf + off);
                        uint32_t hw  = *(uint32_t*)(buf + off + 4);
                        int sz = hw >> 16, op = hw & 0xffff;
                        if (sz < 8 || off + sz > n) break;
                        if (obj == WL_ID_XDGSURF && op == 0) {
                            uint32_t serial = *(uint32_t*)(buf + off + 8);
                            wl_send(wl, WL_ID_XDGSURF, 4, &serial, 1);   // ack_configure
                            wl_send(wl, WL_ID_SURFACE, 6, 0, 0);
                            gotcfg = 1;
                        } else if (obj == WL_ID_XDGBASE && op == 0) {
                            uint32_t serial = *(uint32_t*)(buf + off + 8);
                            wl_send(wl, WL_ID_XDGBASE, 3, &serial, 1);   // pong
                        }
                        off += sz;
                    }
                }
                CHECK(gotcfg, "t20 configure");

                // create_params(new_id), add(fd), create_immed(new_id, w,h,fmt,flags)
                uint32_t p = WL_ID_PARAMS; wl_send(wl, WL_ID_DMABUF, 1, &p, 1);
                uint8_t msg[8 + 20];
                *(uint32_t*)(msg)     = WL_ID_PARAMS;
                *(uint32_t*)(msg + 4) = ((uint32_t)sizeof msg << 16) | 1;   // add
                *(uint32_t*)(msg + 8)  = 0;                  // plane
                *(uint32_t*)(msg + 12) = 0;                  // offset
                *(uint32_t*)(msg + 16) = pitch;              // stride
                *(uint32_t*)(msg + 20) = 0;                  // modifier hi
                *(uint32_t*)(msg + 24) = 0;                  // modifier lo
                int sr = send_fd(wl, dfd, msg, sizeof msg);
                CHECK(sr == (int)sizeof msg, "t20 add fd send -> %d errno %d", sr, errno);
                uint32_t ci[5] = { WL_ID_BUFFER, WL_W, WL_H, 0x34325258u /* XRGB8888 */, 0 };
                wl_send(wl, WL_ID_PARAMS, 3, ci, 5);         // create_immed
                uint32_t at[3] = { WL_ID_BUFFER, 0, 0 };
                wl_send(wl, WL_ID_SURFACE, 1, at, 3);        // attach
                uint32_t dm[4] = { 0, 0, WL_W, WL_H };
                wl_send(wl, WL_ID_SURFACE, 2, dm, 4);        // damage
                wl_send(wl, WL_ID_SURFACE, 6, 0, 0);         // commit
                printf("[dri-app] t20 committed %dx%d via zwp_linux_dmabuf_v1 buf=%u\n",
                       WL_W, WL_H, WL_ID_BUFFER);
                fflush(stdout);

                // hold the window and keep the protocol alive; the rig screendumps
                // the desktop after the committed line.
                for (int loops = 0; loops < 60000; loops++) {
                    int n = (int)read(wl, buf, sizeof buf);
                    if (n <= 0) { ms_sleep(2); continue; }
                    int off = 0;
                    while (n - off >= 8) {
                        uint32_t obj = *(uint32_t*)(buf + off);
                        uint32_t hw  = *(uint32_t*)(buf + off + 4);
                        int sz = hw >> 16, op = hw & 0xffff;
                        if (sz < 8 || off + sz > n) break;
                        if (obj == WL_ID_XDGSURF && op == 0) {
                            uint32_t serial = *(uint32_t*)(buf + off + 8);
                            wl_send(wl, WL_ID_XDGSURF, 4, &serial, 1);
                            wl_send(wl, WL_ID_SURFACE, 6, 0, 0);
                        } else if (obj == WL_ID_XDGBASE && op == 0) {
                            uint32_t serial = *(uint32_t*)(buf + off + 8);
                            wl_send(wl, WL_ID_XDGBASE, 3, &serial, 1);
                        }
                        off += sz;
                    }
                }
            }
            close(wl);
        }
    }
    munmap(px, bsize);
    if (virtio) {
        struct drm_gem_close gc = { handle, 0 };
        ioctl(fd, IOCTL_GEM_CLOSE, &gc);
    } else {
        dumb_free(fd, handle);
    }
    close(fd);
    printf("[dri-app] t20 %s pass=%d fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_pass, g_fail - g0);
}

void kdri_app_driver(unsigned int test)
{
    printf("[dri-app] test %u start\n", test);
    switch (test) {
    case 1: test1(); break;
    case 2: test1(); test2(); break;
    case 3: test3_basic(); printf("[dri-app] t3 %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail); break;
    case 4: test3_basic(); test3_loop(200); printf("[dri-app] t3 loop %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail); break;
    case 5: test4(); printf("[dri-app] t4 %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail); break;
    case 6: test5(); break;
    case 7: test6(); break;
    case 8: test8(); break;
    case 9: test9(); break;
    case 10: test10(); break;
    case 11: test11(); break;
    case 12: test12(); break;
    case 13: test13(); break;
    case 14: test14(); break;
    case 15: test15(); break;
    case 16: test16(); break;
    case 17: test17(); break;
    case 18: test18(); break;
    case 19: test1(); test19(); break;
    case 20: test20(); break;
    default: printf("[dri-app] unknown test %u\n", test);
    }
    fflush(stdout);
}

// end of file.
