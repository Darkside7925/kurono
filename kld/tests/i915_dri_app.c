// the i915 family's /dev/dri test program (kurono.kld.dri.test=N). It has the same interface as
// dri_app.c, but its checks match what the i915 family serves today: the ioctls that need no buffer
// mapping, the KMS reads and the dumb-buffer path, all on upstream i915 code.

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <poll.h>
#include <sys/eventfd.h>

static int g_fail;
static int g_pass;

#define CHECK(cond, ...) do { \
    if (cond) { g_pass++; } else { g_fail++; printf("[dri-app] CHECK FAILED line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

// uapi: only what these tests use (copied from include/uapi/drm)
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
struct drm_mode_fb_cmd2 {
    uint32_t fb_id, width, height, pixel_format, flags;
    uint32_t handles[4], pitches[4], offsets[4];
    uint64_t modifier[4];
};
struct drm_mode_fb_cmd { uint32_t fb_id, width, height, pitch, bpp, depth, handle; };
struct drm_mode_crtc_page_flip { uint32_t crtc_id, fb_id, flags, reserved; uint64_t user_data; };
struct drm_event_vblank { uint32_t type, length; uint64_t user_data; uint32_t tv_sec, tv_usec, sequence, crtc_id; };
// the legacy frame-pacing ioctl a compositor still uses (drmWaitVBlank)
struct drm_wait_vblank_request { uint32_t type, sequence; uint64_t signal; };
struct drm_wait_vblank_reply { uint32_t type, sequence; int64_t tval_sec, tval_usec; };
union drm_wait_vblank { struct drm_wait_vblank_request request; struct drm_wait_vblank_reply reply; };
// the uapi values (include/uapi/drm/drm.h): ABSOLUTE is 0, RELATIVE is bit0,
// and a wait targets crtc INDEX 0 unless the high-crtc bits select another.
// the index is the position in GETRESOURCES' crtc array (drm_for_each_crtc
// order), not the crtc id.
#define DRM_VBLANK_ABSOLUTE 0x0
#define DRM_VBLANK_RELATIVE 0x1
#define DRM_VBLANK_EVENT 0x04000000
#define DRM_VBLANK_HIGH_CRTC(idx) (((idx) << 1) & 0x3e)
#define DRM_EVENT_VBLANK 0x01
struct drm_mode_obj_get_properties { uint64_t props_ptr, prop_values_ptr; uint32_t count_props, obj_id, obj_type; };
struct drm_mode_get_property {
    uint64_t values_ptr, enum_blob_ptr;
    uint32_t prop_id, flags;
    char name[32];
    uint32_t count_values, count_enum_blobs;
};
struct drm_mode_create_blob { uint64_t data; uint32_t length, blob_id; };
struct drm_mode_atomic {
    uint32_t flags, count_objs;
    uint64_t objs_ptr, count_props_ptr, props_ptr, prop_values_ptr, reserved, user_data;
};
struct drm_prime_handle { uint32_t handle, flags; int32_t fd; };
struct drm_syncobj_create  { uint32_t handle, flags; };
struct drm_syncobj_destroy { uint32_t handle, pad; };
struct drm_syncobj_handle  { uint32_t handle, flags; int32_t fd; uint32_t pad; };
struct drm_syncobj_array   { uint64_t handles; uint32_t count_handles, pad; };
struct drm_syncobj_wait {
    uint64_t handles; int64_t timeout_nsec;
    uint32_t count_handles, flags, first_signaled, pad;
    uint64_t deadline_nsec;
};
struct drm_syncobj_timeline_array { uint64_t handles, points; uint32_t count_handles, flags; };
struct drm_syncobj_timeline_wait {
    uint64_t handles, points; int64_t timeout_nsec;
    uint32_t count_handles, flags, first_signaled, pad;
    uint64_t deadline_nsec;
};
struct drm_syncobj_transfer {
    uint32_t src_handle, dst_handle; uint64_t src_point, dst_point; uint32_t flags, pad;
};
struct drm_syncobj_eventfd {
    uint32_t handle, flags; uint64_t point; int32_t fd; uint32_t pad;
};
struct drm_i915_getparam { int32_t param, pad; int32_t *value; };
struct drm_i915_gem_create { uint64_t size; uint32_t handle, pad; };
struct drm_i915_gem_mmap { uint32_t handle, pad; uint64_t offset, size, addr_ptr, flags; };
struct drm_i915_gem_mmap_offset { uint32_t handle, pad; uint64_t offset, flags, extensions; };
struct drm_gem_close { uint32_t handle, pad; };
struct drm_i915_query { uint32_t num_items, flags; uint64_t items_ptr; };
struct drm_i915_query_item { uint64_t query_id; int32_t length; uint32_t flags; uint64_t data_ptr; };
struct drm_i915_memory_region_info {
    struct { uint16_t memory_class, memory_instance; } region;
    uint32_t rsvd0;
    uint64_t probed_size, unallocated_size;
    union {
        uint64_t rsvd1[8];
        struct { uint64_t probed_cpu_visible_size, unallocated_cpu_visible_size; };
    };
};
struct drm_i915_query_memory_regions {
    uint32_t num_regions, rsvd[3];
    struct drm_i915_memory_region_info regions[];
};
// GEM_CREATE_EXT and its userspace extension chain (the modern Mesa create path)
struct i915_user_extension { uint64_t next_extension; uint32_t name, flags, rsvd[4]; };
struct drm_i915_gem_create_ext { uint64_t size; uint32_t handle, flags; uint64_t extensions; };
struct drm_i915_gem_memory_class_instance { uint16_t memory_class, memory_instance; };
struct drm_i915_gem_create_ext_memory_regions {
    struct i915_user_extension base;
    uint32_t pad, num_regions;
    uint64_t regions;
};
struct drm_i915_gem_create_ext_set_pat {
    struct i915_user_extension base;
    uint32_t pat_index, rsvd;
};
struct drm_i915_gem_create_ext_protected_content {
    struct i915_user_extension base;
    uint32_t flags;
};
struct drm_mode_get_blob { uint32_t blob_id, length; uint64_t data; };
_Static_assert(sizeof(struct drm_syncobj_timeline_wait) == 48, "drm_syncobj_timeline_wait layout");
_Static_assert(sizeof(struct drm_syncobj_transfer) == 32, "drm_syncobj_transfer layout");
_Static_assert(sizeof(struct drm_syncobj_eventfd) == 24, "drm_syncobj_eventfd layout");
_Static_assert(sizeof(struct drm_i915_getparam) == 16, "drm_i915_getparam layout");
_Static_assert(sizeof(struct drm_i915_gem_create) == 16, "drm_i915_gem_create layout");
_Static_assert(sizeof(struct drm_i915_gem_mmap) == 40, "drm_i915_gem_mmap layout");
_Static_assert(sizeof(struct drm_i915_gem_mmap_offset) == 32, "drm_i915_gem_mmap_offset layout");
_Static_assert(sizeof(struct drm_gem_close) == 8, "drm_gem_close layout");
_Static_assert(sizeof(struct drm_i915_query) == 16, "drm_i915_query layout");
_Static_assert(sizeof(struct drm_i915_query_item) == 24, "drm_i915_query_item layout");
_Static_assert(sizeof(struct drm_i915_memory_region_info) == 88, "drm_i915_memory_region_info layout");
_Static_assert(sizeof(struct drm_i915_query_memory_regions) == 16, "drm_i915_query_memory_regions layout");
_Static_assert(sizeof(struct i915_user_extension) == 32, "i915_user_extension layout");
_Static_assert(sizeof(struct drm_i915_gem_create_ext) == 24, "drm_i915_gem_create_ext layout");
_Static_assert(sizeof(struct drm_i915_gem_memory_class_instance) == 4, "memory_class_instance layout");
_Static_assert(sizeof(struct drm_i915_gem_create_ext_memory_regions) == 48, "create_ext_memory_regions layout");
_Static_assert(sizeof(struct drm_i915_gem_create_ext_set_pat) == 40, "create_ext_set_pat layout");
_Static_assert(sizeof(struct drm_i915_gem_create_ext_protected_content) == 40, "create_ext_protected layout");
_Static_assert(sizeof(struct drm_mode_get_blob) == 16, "drm_mode_get_blob layout");
_Static_assert(sizeof(union drm_wait_vblank) == 24, "drm_wait_vblank layout");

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
#define IOCTL_ADDFB2      _IOWR(DRM_IOCTL_BASE, 0xB8, struct drm_mode_fb_cmd2)
#define IOCTL_RMFB        _IOWR(DRM_IOCTL_BASE, 0xAF, unsigned int)
#define IOCTL_GETFB       _IOWR(DRM_IOCTL_BASE, 0xAD, struct drm_mode_fb_cmd)
#define IOCTL_GETFB2      _IOWR(DRM_IOCTL_BASE, 0xCE, struct drm_mode_fb_cmd2)
#define IOCTL_PAGE_FLIP   _IOWR(DRM_IOCTL_BASE, 0xB0, struct drm_mode_crtc_page_flip)
#define IOCTL_WAIT_VBLANK _IOWR(DRM_IOCTL_BASE, 0x3a, union drm_wait_vblank)
#define IOCTL_SETCRTC     _IOWR(DRM_IOCTL_BASE, 0xA2, struct drm_mode_crtc)
#define IOCTL_SET_MASTER  _IO(DRM_IOCTL_BASE, 0x1E)
#define IOCTL_OBJ_GETPROPS _IOWR(DRM_IOCTL_BASE, 0xB9, struct drm_mode_obj_get_properties)
#define IOCTL_GETPROPERTY _IOWR(DRM_IOCTL_BASE, 0xAA, struct drm_mode_get_property)
#define IOCTL_CREATEBLOB  _IOWR(DRM_IOCTL_BASE, 0xBD, struct drm_mode_create_blob)
#define IOCTL_GETPROPBLOB _IOWR(DRM_IOCTL_BASE, 0xAC, struct drm_mode_get_blob)
#define IOCTL_ATOMIC      _IOWR(DRM_IOCTL_BASE, 0xBC, struct drm_mode_atomic)
#define IOCTL_PRIME_H2F   _IOWR(DRM_IOCTL_BASE, 0x2d, struct drm_prime_handle)
#define IOCTL_PRIME_F2H   _IOWR(DRM_IOCTL_BASE, 0x2e, struct drm_prime_handle)
#define IOCTL_SYNCOBJ_CREATE  _IOWR(DRM_IOCTL_BASE, 0xBF, struct drm_syncobj_create)
#define IOCTL_SYNCOBJ_DESTROY _IOWR(DRM_IOCTL_BASE, 0xC0, struct drm_syncobj_destroy)
#define IOCTL_SYNCOBJ_H2F     _IOWR(DRM_IOCTL_BASE, 0xC1, struct drm_syncobj_handle)
#define IOCTL_SYNCOBJ_F2H     _IOWR(DRM_IOCTL_BASE, 0xC2, struct drm_syncobj_handle)
#define IOCTL_SYNCOBJ_WAIT    _IOWR(DRM_IOCTL_BASE, 0xC3, struct drm_syncobj_wait)
#define IOCTL_SYNCOBJ_RESET   _IOWR(DRM_IOCTL_BASE, 0xC4, struct drm_syncobj_array)
#define IOCTL_SYNCOBJ_SIGNAL  _IOWR(DRM_IOCTL_BASE, 0xC5, struct drm_syncobj_array)
#define IOCTL_SYNCOBJ_QUERY   _IOWR(DRM_IOCTL_BASE, 0xCB, struct drm_syncobj_timeline_array)
#define IOCTL_SYNCOBJ_TL_SIGNAL _IOWR(DRM_IOCTL_BASE, 0xCD, struct drm_syncobj_timeline_array)
#define IOCTL_SYNCOBJ_TL_WAIT _IOWR(DRM_IOCTL_BASE, 0xCA, struct drm_syncobj_timeline_wait)
#define IOCTL_SYNCOBJ_TRANSFER _IOWR(DRM_IOCTL_BASE, 0xCC, struct drm_syncobj_transfer)
#define IOCTL_SYNCOBJ_EVENTFD  _IOWR(DRM_IOCTL_BASE, 0xCF, struct drm_syncobj_eventfd)
#define IOCTL_I915_GETPARAM   _IOWR(DRM_IOCTL_BASE, 0x46, struct drm_i915_getparam)
#define IOCTL_I915_GEM_CREATE _IOWR(DRM_IOCTL_BASE, 0x5b, struct drm_i915_gem_create)
#define IOCTL_I915_GEM_MMAP   _IOWR(DRM_IOCTL_BASE, 0x5e, struct drm_i915_gem_mmap)
#define IOCTL_I915_GEM_MMAP_OFFSET _IOWR(DRM_IOCTL_BASE, 0x64, struct drm_i915_gem_mmap_offset)
#define IOCTL_GEM_CLOSE       _IOW(DRM_IOCTL_BASE, 0x09, struct drm_gem_close)
#define IOCTL_I915_QUERY      _IOWR(DRM_IOCTL_BASE, 0x79, struct drm_i915_query)
#define IOCTL_I915_GEM_CREATE_EXT _IOWR(DRM_IOCTL_BASE, 0x7c, struct drm_i915_gem_create_ext)

static void *fresh(size_t bytes)
{
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

static int open_card(void) { return open("/dev/dri/card0", O_RDWR | O_CLOEXEC); }

// test 1: open, VERSION, GET_CAP, GET_UNIQUE, hostile arguments
static void test1(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open card0 -> %d errno %d", fd, errno);
    if (fd < 0) { printf("[dri-app] t1 FAIL fail=1\n"); return; }
    printf("[dri-app] t1 open card0 fd=%d\n", fd);

    struct drm_version v;
    memset(&v, 0, sizeof v);
    CHECK(ioctl(fd, IOCTL_VERSION, &v) == 0, "VERSION sizes errno %d", errno);
    char *buf = fresh(8192);
    CHECK(buf != NULL, "mmap");
    if (buf) {
        struct drm_version w;
        memset(&w, 0, sizeof w);
        w.name = buf; w.name_len = 64; w.date = buf + 128; w.date_len = 64;
        w.desc = buf + 256; w.desc_len = 128;
        CHECK(ioctl(fd, IOCTL_VERSION, &w) == 0, "VERSION fill errno %d", errno);
        printf("[dri-app] t1 version %d.%d.%d name=\"%.*s\" date=\"%.*s\"\n",
               v.version_major, v.version_minor, v.version_patchlevel,
               (int)w.name_len, buf, (int)w.date_len, buf + 128);
        CHECK(w.name_len == 4 && memcmp(buf, "i915", 4) == 0, "driver name is not i915");
        CHECK(v.version_major == 1, "major version %d", v.version_major);
    }

    struct drm_get_cap c;
    memset(&c, 0, sizeof c);
    c.capability = 1; // DRM_CAP_DUMB_BUFFER
    CHECK(ioctl(fd, IOCTL_GET_CAP, &c) == 0, "GET_CAP errno %d", errno);
    printf("[dri-app] t1 cap DUMB_BUFFER=%llu\n", (unsigned long long)c.value);
    CHECK(c.value == 1, "DUMB_BUFFER cap %llu", (unsigned long long)c.value);

    struct drm_unique u;
    memset(&u, 0, sizeof u);
    int r = ioctl(fd, IOCTL_GET_UNIQUE, &u);
    printf("[dri-app] t1 unique r=%d len=%zu\n", r, u.unique_len);

    errno = 0;
    CHECK(ioctl(fd, _IO(DRM_IOCTL_BASE, 0xFE), 0) == -1 && (errno == ENOTTY || errno == EINVAL),
          "unknown ioctl -> errno %d", errno);
    errno = 0;
    CHECK(ioctl(fd, IOCTL_VERSION, (void *)0xffff800000001000ull) == -1 && errno == EFAULT,
          "kernel pointer -> errno %d", errno);
    errno = 0;
    CHECK(ioctl(fd, IOCTL_VERSION, (void *)0x10) == -1 && errno == EFAULT,
          "tiny pointer -> errno %d", errno);

    int fd2 = dup(fd);
    close(fd);
    memset(&v, 0, sizeof v);
    CHECK(ioctl(fd2, IOCTL_VERSION, &v) == 0, "ioctl on the dup after closing the original");
    close(fd2);
    errno = 0;
    CHECK(ioctl(fd2, IOCTL_VERSION, &v) == -1 && errno == EBADF, "ioctl on a closed fd -> errno %d", errno);

    int fd3 = open_card();
    CHECK(fd3 >= 0, "reopen errno %d", errno);
    if (fd3 >= 0) close(fd3);
    errno = 0;
    CHECK(open("/dev/dri/card7", O_RDWR) == -1 && errno == ENOENT, "card7 -> errno %d", errno);

    // the render node is a separate minor over the same driver. no KMS master,
    // but VERSION and the i915 GETPARAM a compute client opens it for work.
    int rf = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    CHECK(rf >= 0, "open renderD128 -> %d errno %d", rf, errno);
    if (rf >= 0) {
        char rb[64];
        struct drm_version rv;
        memset(&rv, 0, sizeof rv);
        rv.name = rb; rv.name_len = sizeof rb;
        CHECK(ioctl(rf, IOCTL_VERSION, &rv) == 0 && rv.name_len == 4 && memcmp(rb, "i915", 4) == 0,
              "render VERSION errno %d", errno);
        int chip = 0;
        struct drm_i915_getparam gp = { 4 /* CHIPSET_ID */, 0, &chip };
        int gr = ioctl(rf, IOCTL_I915_GETPARAM, &gp);
        printf("[dri-app] t1 render GETPARAM chipset r=%d id=0x%x\n", gr, chip);
        CHECK(gr == 0 && chip == 0x7D67, "GETPARAM CHIPSET_ID r=%d id=0x%x errno %d", gr, chip, errno);
        int rev = -1;
        gp.param = 32 /* REVISION */; gp.value = &rev;
        CHECK(ioctl(rf, IOCTL_I915_GETPARAM, &gp) == 0 && rev >= 0, "GETPARAM REVISION %d errno %d", rev, errno);
        close(rf);
    }

    printf("[dri-app] t1 %s pass=%d fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_pass, g_fail - g0);
}

// test 2: the KMS read ioctls with nested pointers
static void test2(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open errno %d", errno);
    if (fd < 0) { printf("[dri-app] t2 FAIL fail=1\n"); return; }
    struct drm_set_client_cap cc = { 2 /* UNIVERSAL_PLANES */, 1 };
    CHECK(ioctl(fd, IOCTL_SET_CLIENT_CAP, &cc) == 0, "SET_CLIENT_CAP errno %d", errno);

    struct drm_mode_card_res res;
    memset(&res, 0, sizeof res);
    CHECK(ioctl(fd, IOCTL_GETRESOURCES, &res) == 0, "GETRESOURCES counts errno %d", errno);
    printf("[dri-app] t2 resources crtcs=%u connectors=%u encoders=%u fbs=%u size %u..%ux%u..%u\n",
           res.count_crtcs, res.count_connectors, res.count_encoders, res.count_fbs,
           res.min_width, res.max_width, res.min_height, res.max_height);
    CHECK(res.count_crtcs >= 1 && res.count_connectors >= 1, "no kms objects");

    uint32_t *page = fresh(4 * 4096);
    CHECK(page != NULL, "mmap");
    if (!page) { close(fd); printf("[dri-app] t2 FAIL fail=1\n"); return; }
    uint32_t *crtcs = page, *conns = page + 256, *encs = page + 512;
    res.crtc_id_ptr = (uintptr_t)crtcs; res.connector_id_ptr = (uintptr_t)conns;
    res.encoder_id_ptr = (uintptr_t)encs;
    res.fb_id_ptr = 0; res.count_fbs = 0;
    CHECK(ioctl(fd, IOCTL_GETRESOURCES, &res) == 0, "GETRESOURCES fill errno %d", errno);
    printf("[dri-app] t2 crtc=%u connector=%u encoder=%u\n", crtcs[0], conns[0], encs[0]);
    CHECK(crtcs[0] && conns[0], "ids are zero");

    for (uint32_t i = 0; i < res.count_connectors && i < 4; i++) {
        struct drm_mode_get_connector gc;
        memset(&gc, 0, sizeof gc);
        gc.connector_id = conns[i];
        CHECK(ioctl(fd, IOCTL_GETCONNECTOR, &gc) == 0, "GETCONNECTOR counts errno %d", errno);
        printf("[dri-app] t2 connector %u type=%u connection=%u modes=%u props=%u mm=%ux%u\n",
               gc.connector_id, gc.connector_type, gc.connection, gc.count_modes,
               gc.count_props, gc.mm_width, gc.mm_height);
        struct drm_mode_modeinfo *modes = fresh(64 * sizeof(struct drm_mode_modeinfo));
        uint32_t *props = fresh(8192);
        uint32_t *encl = fresh(4096);
        uint32_t nm = gc.count_modes, np = gc.count_props, ne = gc.count_encoders;
        // every output pointer the kernel would write must be real: an unset one
        // (NULL) makes the driver's copy_to_user fail the whole ioctl with EFAULT.
        //
        if (modes && props && encl && nm <= 64 && np <= 512 && ne <= 1024) {
            gc.modes_ptr = (uintptr_t)modes; gc.props_ptr = (uintptr_t)props;
            gc.prop_values_ptr = (uintptr_t)(props + 1024);
            gc.encoders_ptr = (uintptr_t)encl;
            CHECK(ioctl(fd, IOCTL_GETCONNECTOR, &gc) == 0, "GETCONNECTOR fill errno %d", errno);
            for (uint32_t m = 0; m < nm && m < 4; m++)
                printf("[dri-app] t2   mode %s %ux%u@%u type=0x%x\n", modes[m].name,
                       modes[m].hdisplay, modes[m].vdisplay, modes[m].vrefresh, modes[m].type);
            if (nm) CHECK(modes[0].hdisplay > 0 && modes[0].vdisplay > 0, "first mode is empty");
        }
        if (modes) munmap(modes, 64 * sizeof(struct drm_mode_modeinfo));
        if (props) munmap(props, 8192);
        if (encl) munmap(encl, 4096);
    }

    struct drm_mode_get_encoder ge;
    memset(&ge, 0, sizeof ge);
    ge.encoder_id = encs[0];
    CHECK(ioctl(fd, IOCTL_GETENCODER, &ge) == 0, "GETENCODER errno %d", errno);
    printf("[dri-app] t2 encoder %u type=%u crtc=%u possible=0x%x\n", ge.encoder_id,
           ge.encoder_type, ge.crtc_id, ge.possible_crtcs);

    struct drm_mode_crtc cr;
    memset(&cr, 0, sizeof cr);
    cr.crtc_id = crtcs[0];
    CHECK(ioctl(fd, IOCTL_GETCRTC, &cr) == 0, "GETCRTC errno %d", errno);
    printf("[dri-app] t2 crtc %u fb=%u mode_valid=%u %ux%u\n", cr.crtc_id, cr.fb_id,
           cr.mode_valid, cr.mode.hdisplay, cr.mode.vdisplay);
    CHECK(cr.crtc_id == crtcs[0], "GETCRTC answered another crtc");

    struct drm_mode_get_plane_res pr;
    memset(&pr, 0, sizeof pr);
    CHECK(ioctl(fd, IOCTL_PLANE_RES, &pr) == 0, "PLANE_RES errno %d", errno);
    uint32_t *pl = page + 1024;
    pr.plane_id_ptr = (uintptr_t)pl;
    CHECK(ioctl(fd, IOCTL_PLANE_RES, &pr) == 0, "PLANE_RES fill errno %d", errno);
    printf("[dri-app] t2 planes=%u first=%u\n", pr.count_planes, pl[0]);
    CHECK(pr.count_planes >= 1 && pl[0], "no planes");
    for (uint32_t i = 0; i < pr.count_planes && i < 4; i++) {
        struct drm_mode_get_plane gp;
        memset(&gp, 0, sizeof gp);
        gp.plane_id = pl[i];
        CHECK(ioctl(fd, IOCTL_GETPLANE, &gp) == 0, "GETPLANE errno %d", errno);
        printf("[dri-app] t2 plane %u crtc=%u fb=%u formats=%u\n", gp.plane_id, gp.crtc_id,
               gp.fb_id, gp.count_format_types);
        CHECK(gp.count_format_types >= 1, "plane has no formats");
    }

    struct drm_mode_card_res bad = res;
    bad.crtc_id_ptr = 0xffff800000003000ull;
    errno = 0;
    CHECK(ioctl(fd, IOCTL_GETRESOURCES, &bad) == -1 && errno == EFAULT,
          "kernel output pointer -> errno %d", errno);
    close(fd);
    printf("[dri-app] t2 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 3 checks a dumb buffer and its gem mmap. each pfn is recorded and the
// kernel maps those frames, so the memory must be readable and writable.
static void test3(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open errno %d", errno);
    if (fd < 0) { printf("[dri-app] t3 FAIL fail=1\n"); return; }

    struct drm_mode_create_dumb c;
    memset(&c, 0, sizeof c);
    c.width = 1024; c.height = 768; c.bpp = 32;
    CHECK(ioctl(fd, IOCTL_CREATE_DUMB, &c) == 0, "CREATE_DUMB errno %d", errno);
    printf("[dri-app] t3 dumb handle=%u pitch=%u size=%llu\n", c.handle, c.pitch,
           (unsigned long long)c.size);
    CHECK(c.handle && c.pitch >= 1024 * 4 && c.size >= 1024ull * 768 * 4, "dumb geometry");

    struct drm_mode_map_dumb m;
    memset(&m, 0, sizeof m);
    m.handle = c.handle;
    CHECK(ioctl(fd, IOCTL_MAP_DUMB, &m) == 0, "MAP_DUMB errno %d", errno);
    printf("[dri-app] t3 map offset=0x%llx\n", (unsigned long long)m.offset);

    uint32_t *p = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
    CHECK(p != MAP_FAILED, "mmap errno %d", errno);
    if (p != MAP_FAILED) {
        size_t n = c.size / 4;
        p[0] = 0xdeadbeef;
        p[n - 1] = 0xfeedface;
        CHECK(p[0] == 0xdeadbeef && p[n - 1] == 0xfeedface, "readback");
        // a second mapping of the same object is the same memory
        uint32_t *q = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
        CHECK(q != MAP_FAILED, "second mmap errno %d", errno);
        if (q != MAP_FAILED) {
            CHECK(q[0] == 0xdeadbeef, "second mapping sees the data");
            q[0] = 0x12345678;
            CHECK(p[0] == 0x12345678, "writes are shared");
            munmap(q, c.size);
        }
        munmap(p, c.size);
    }

    // hostile mmap arguments must be refused, not accepted
    errno = 0;
    CHECK(mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, m.offset) == MAP_FAILED,
          "MAP_PRIVATE accepted");
    errno = 0;
    CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, m.offset + 5) == MAP_FAILED,
          "unaligned offset accepted");

    struct drm_mode_destroy_dumb d = { c.handle };
    CHECK(ioctl(fd, IOCTL_DESTROY_DUMB, &d) == 0, "DESTROY_DUMB errno %d", errno);
    close(fd);
    printf("[dri-app] t3 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 4 drives a KMS mode from a program: an atomic commit, a TEST_ONLY pass, a
// real commit, readback and a page flip event. the probe's crtc stays untouched.
static uint32_t find_prop(int fd, uint32_t obj, uint32_t type, const char *name)
{
    uint32_t ids[128];
    uint64_t vals[128];
    struct drm_mode_obj_get_properties gp;
    memset(&gp, 0, sizeof gp);
    gp.obj_id = obj;
    gp.obj_type = type;
    if (ioctl(fd, IOCTL_OBJ_GETPROPS, &gp) || !gp.count_props)
        return 0;
    uint32_t n = gp.count_props > 128 ? 128 : gp.count_props;
    gp.props_ptr = (uintptr_t)ids;
    gp.prop_values_ptr = (uintptr_t)vals;
    gp.count_props = n;
    if (ioctl(fd, IOCTL_OBJ_GETPROPS, &gp))
        return 0;
    for (uint32_t i = 0; i < n; i++) {
        struct drm_mode_get_property pr;
        memset(&pr, 0, sizeof pr);
        pr.prop_id = ids[i];
        if (ioctl(fd, IOCTL_GETPROPERTY, &pr))
            continue;
        if (!strcmp(pr.name, name))
            return ids[i];
    }
    return 0;
}

// an off commit is the full modetest disable with MODE_ID, ACTIVE, CRTC_ID and
// FB_ID all 0. leaving MODE_ID set fails with -EINVAL. NO_IN_FENCE means -1 is legal.
#define NO_IN_FENCE (-2)
// OUT_FENCE_PTR is a CRTC property whose value is a user pointer. test 10 sets it
// only on the commits it means to; every other test leaves the sentinel and
// atomic_set adds no such property. 0 is upstream's own "no out fence" value
// (a NULL pointer), so it is a legal property value, not the sentinel.
#define NO_OUT_FENCE (-1)
static int64_t g_atomic_out_fence = NO_OUT_FENCE;
static int atomic_set(int fd, uint32_t crtc, uint32_t conn, uint32_t plane,
                      uint32_t fbid, uint32_t blob, uint32_t w, uint32_t h,
                      uint32_t flags, uint64_t ud, int64_t in_fence)
{
    uint32_t objs[3] = { crtc, conn, plane }, cnt[3] = { 0, 0, 0 };
    uint32_t pid[16];
    uint64_t pv[16];
    int n = 0;
    #define AP(obj, type, nm, val) do { \
        uint32_t _t = find_prop(fd, obj, type, nm); \
        if (!_t) return -100 - n; \
        pid[n] = _t; pv[n] = (val); n++; \
    } while (0)
    AP(crtc, 0xccccccccu, "MODE_ID", blob);
    AP(crtc, 0xccccccccu, "ACTIVE", blob ? 1 : 0);
    if (g_atomic_out_fence != NO_OUT_FENCE)
        AP(crtc, 0xccccccccu, "OUT_FENCE_PTR", (uint64_t)g_atomic_out_fence);
    cnt[0] = (uint32_t)n;
    AP(conn, 0xc0c0c0c0u, "CRTC_ID", blob ? crtc : 0);
    cnt[1] = 1;
    AP(plane, 0xeeeeeeeeu, "FB_ID", fbid);
    AP(plane, 0xeeeeeeeeu, "CRTC_ID", blob ? crtc : 0);
    AP(plane, 0xeeeeeeeeu, "SRC_X", 0); AP(plane, 0xeeeeeeeeu, "SRC_Y", 0);
    AP(plane, 0xeeeeeeeeu, "SRC_W", (uint64_t)w << 16); AP(plane, 0xeeeeeeeeu, "SRC_H", (uint64_t)h << 16);
    AP(plane, 0xeeeeeeeeu, "CRTC_X", 0); AP(plane, 0xeeeeeeeeu, "CRTC_Y", 0);
    AP(plane, 0xeeeeeeeeu, "CRTC_W", w); AP(plane, 0xeeeeeeeeu, "CRTC_H", h);
    if (in_fence != NO_IN_FENCE)
        AP(plane, 0xeeeeeeeeu, "IN_FENCE_FD", (uint64_t)in_fence);
    #undef AP
    cnt[2] = (uint32_t)n - cnt[0] - cnt[1];
    struct drm_mode_atomic at;
    memset(&at, 0, sizeof at);
    at.flags = flags;
    at.count_objs = 3;
    at.objs_ptr = (uintptr_t)objs;
    at.count_props_ptr = (uintptr_t)cnt;
    at.props_ptr = (uintptr_t)pid;
    at.prop_values_ptr = (uintptr_t)pv;
    at.user_data = ud;
    return ioctl(fd, IOCTL_ATOMIC, &at) ? -errno : 0;
}

// the output an atomic test takes: a connected connector whose crtc no client is
// driving. the client's probe output is whatever has an active mode; leave it
// alone, so the pipe crc baseline still holds. returns 0 when there is a free
// output, -1 when there is none (a one-output variant: nothing to take without
// disturbing the baseline), -2 when the plane lookup fails.
struct free_output {
    uint32_t crtc, conn, crtc_idx, plane, w, h;
    struct drm_mode_modeinfo mi;
};
static int pick_free_output(int fd, const char *tag, struct free_output *o)
{
    struct drm_set_client_cap cc = { 2, 1 }, ca = { 3, 1 };
    CHECK(ioctl(fd, IOCTL_SET_CLIENT_CAP, &cc) == 0, "UNIVERSAL_PLANES cap errno %d", errno);
    CHECK(ioctl(fd, IOCTL_SET_CLIENT_CAP, &ca) == 0, "ATOMIC cap errno %d", errno);

    struct drm_mode_card_res res;
    memset(&res, 0, sizeof res);
    CHECK(ioctl(fd, IOCTL_GETRESOURCES, &res) == 0, "GETRESOURCES errno %d", errno);
    uint32_t ids[512] = { 0 };
    res.crtc_id_ptr = (uintptr_t)ids;
    res.connector_id_ptr = (uintptr_t)(ids + 64);
    res.encoder_id_ptr = (uintptr_t)(ids + 128);
    res.fb_id_ptr = (uintptr_t)(ids + 192);
    if (res.count_crtcs > 64) res.count_crtcs = 64;
    if (res.count_connectors > 64) res.count_connectors = 64;
    if (res.count_encoders > 64) res.count_encoders = 64;
    if (res.count_fbs > 64) res.count_fbs = 64;
    CHECK(ioctl(fd, IOCTL_GETRESOURCES, &res) == 0, "GETRESOURCES fill errno %d", errno);

    uint32_t crtc = 0, conn = 0, crtc_idx = 0;
    struct drm_mode_modeinfo mi;
    memset(&mi, 0, sizeof mi);
    struct drm_mode_crtc busy[64];
    uint32_t nbusy = 0;
    for (uint32_t i = 0; i < res.count_crtcs && nbusy < 64; i++) {
        struct drm_mode_crtc cr;
        memset(&cr, 0, sizeof cr);
        cr.crtc_id = ids[i];
        if (!ioctl(fd, IOCTL_GETCRTC, &cr) && cr.mode_valid && cr.mode.hdisplay)
            busy[nbusy++] = cr;
    }
    for (uint32_t i = 0; i < res.count_connectors && !crtc; i++) {
        uint32_t cid = ids[64 + i];
        struct drm_mode_get_connector gc;
        memset(&gc, 0, sizeof gc);
        gc.connector_id = cid;
        if (ioctl(fd, IOCTL_GETCONNECTOR, &gc) || gc.connection != 1 || !gc.count_modes)
            continue;
        // an encoder already feeding an active crtc cannot be taken twice: the
        // commit would move the client's live output. skip that connector.
        //
        struct drm_mode_get_encoder ge;
        memset(&ge, 0, sizeof ge);
        ge.encoder_id = gc.encoder_id;
        int enc_active = 0;
        for (uint32_t b = 0; b < nbusy; b++)
            if (ge.encoder_id && !ioctl(fd, IOCTL_GETENCODER, &ge) && ge.crtc_id == busy[b].crtc_id)
                enc_active = 1;
        if (enc_active) {
            printf("[dri-app] %s connector %u encoder %u already drives crtc %u, skip\n",
                   tag, cid, gc.encoder_id, ge.crtc_id);
            continue;
        }
        for (uint32_t k = 0; k < res.count_crtcs; k++) {
            int used = 0;
            for (uint32_t b = 0; b < nbusy; b++)
                if (busy[b].crtc_id == ids[k])
                    used = 1;
            if (used)
                continue;
            crtc = ids[k];
            crtc_idx = k;
            conn = cid;
            break;
        }
        if (crtc) {
            struct drm_mode_modeinfo m0[16];
            uint32_t *enc = (uint32_t *)(ids + 256);
            uint32_t *pr = (uint32_t *)(ids + 320);
            if (gc.count_modes > 16) gc.count_modes = 16;
            gc.modes_ptr = (uintptr_t)m0;
            gc.encoders_ptr = (uintptr_t)enc;
            gc.props_ptr = (uintptr_t)pr;
            gc.prop_values_ptr = (uintptr_t)(ids + 384);
            if (!ioctl(fd, IOCTL_GETCONNECTOR, &gc) && gc.count_modes)
                mi = m0[0];
        }
    }
    if (!crtc) {
        printf("[dri-app] %s no free output, skip (client drives %u of %u crtcs)\n",
               tag, nbusy, res.count_crtcs);
        return -1;
    }
    uint32_t w = mi.hdisplay, h = mi.vdisplay;
    printf("[dri-app] %s target crtc=%u connector=%u %s %ux%u, client drives %u\n",
           tag, crtc, conn, mi.name, w, h, nbusy);
    CHECK(w && h, "mode geometry");

    // the plane to use: a primary plane that works with this crtc. the
    // possible_crtcs bitmask is indexed by crtc position, not crtc id.
    //
    struct drm_mode_get_plane_res pr;
    memset(&pr, 0, sizeof pr);
    uint32_t planes[32 * 4] = { 0 };
    pr.plane_id_ptr = (uintptr_t)planes;
    CHECK(ioctl(fd, IOCTL_PLANE_RES, &pr) == 0, "PLANE_RES errno %d", errno);
    if (pr.count_planes > 32) pr.count_planes = 32;
    CHECK(ioctl(fd, IOCTL_PLANE_RES, &pr) == 0, "PLANE_RES fill errno %d", errno);
    uint32_t plane = 0;
    for (uint32_t i = 0; i < pr.count_planes && !plane; i++) {
        struct drm_mode_get_plane gp;
        memset(&gp, 0, sizeof gp);
        gp.plane_id = planes[i];
        if (ioctl(fd, IOCTL_GETPLANE, &gp))
            continue;
        if (gp.possible_crtcs & (1u << (crtc_idx & 31)))
            plane = planes[i];
    }
    CHECK(plane != 0, "no plane for crtc %u", crtc);
    if (!plane)
        return -2;
    o->crtc = crtc; o->conn = conn; o->crtc_idx = crtc_idx; o->plane = plane;
    o->w = w; o->h = h; o->mi = mi;
    return 0;
}

// create a dumb buffer of the output's size, fill it with two bars, ADDFB2 it,
// and copy the mode into a blob (what a commit needs). <0 on failure.
static int make_fb_and_mode(int fd, const struct free_output *o,
                            struct drm_mode_create_dumb *cd, struct drm_mode_fb_cmd2 *fb,
                            struct drm_mode_create_blob *cb, uint32_t **px_out)
{
    memset(cd, 0, sizeof *cd);
    cd->width = o->w; cd->height = o->h; cd->bpp = 32;
    CHECK(ioctl(fd, IOCTL_CREATE_DUMB, cd) == 0, "CREATE_DUMB errno %d", errno);
    struct drm_mode_map_dumb md;
    memset(&md, 0, sizeof md);
    md.handle = cd->handle;
    CHECK(ioctl(fd, IOCTL_MAP_DUMB, &md) == 0, "MAP_DUMB errno %d", errno);
    uint32_t *px = mmap(NULL, cd->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, md.offset);
    CHECK(px != MAP_FAILED, "mmap errno %d", errno);
    if (px != MAP_FAILED) {
        uint32_t stride = cd->pitch / 4;
        for (uint32_t y = 0; y < o->h; y++)
            for (uint32_t x = 0; x < o->w; x++)
                px[y * stride + x] = (y < o->h / 2) ? 0x00c00000u : 0x0000c000u;   // two bars
    }
    *px_out = px;
    memset(fb, 0, sizeof *fb);
    fb->width = o->w; fb->height = o->h; fb->pixel_format = 0x34325258u;   // XRGB8888
    fb->handles[0] = cd->handle; fb->pitches[0] = cd->pitch;
    CHECK(ioctl(fd, IOCTL_ADDFB2, fb) == 0, "ADDFB2 errno %d", errno);
    printf("[dri-app] fb=%u plane=%u\n", fb->fb_id, o->plane);
    memset(cb, 0, sizeof *cb);
    cb->data = (uintptr_t)&o->mi;
    cb->length = sizeof o->mi;
    CHECK(ioctl(fd, IOCTL_CREATEBLOB, cb) == 0, "CREATEBLOB errno %d", errno);
    return 0;
}

static void test4(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open errno %d", errno);
    if (fd < 0) { printf("[dri-app] t4 FAIL fail=1\n"); return; }

    struct free_output o;
    int prc = pick_free_output(fd, "t4", &o);
    if (prc == -1) {
        close(fd);
        printf("[dri-app] t4 PASS fail=0 (skipped)\n");
        return;
    }
    if (prc < 0) { close(fd); printf("[dri-app] t4 FAIL fail=%d\n", g_fail - g0); return; }
    uint32_t crtc = o.crtc, conn = o.conn, plane = o.plane, w = o.w, h = o.h;

    struct drm_mode_create_dumb cd;
    struct drm_mode_fb_cmd2 fb;
    struct drm_mode_create_blob cb;
    uint32_t *px = MAP_FAILED;
    if (make_fb_and_mode(fd, &o, &cd, &fb, &cb, &px) < 0) {
        close(fd);
        printf("[dri-app] t4 FAIL fail=%d\n", g_fail - g0);
        return;
    }

    // a modeset needs ALLOW_MODESET (0x0400); TEST_ONLY (0x0100) is checked
    // without applying it, and a modeset check needs ALLOW_MODESET as well.
    //
    int r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0500, 0, NO_IN_FENCE);
    printf("[dri-app] t4 TEST_ONLY -> %d\n", r);
    CHECK(r == 0, "TEST_ONLY commit %d", r);

    r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0400, 0, NO_IN_FENCE);
    printf("[dri-app] t4 atomic commit -> %d\n", r);
    CHECK(r == 0, "atomic commit %d", r);
    if (!r) {
        struct drm_mode_crtc cr;
        memset(&cr, 0, sizeof cr);
        cr.crtc_id = crtc;
        CHECK(ioctl(fd, IOCTL_GETCRTC, &cr) == 0, "GETCRTC errno %d", errno);
        printf("[dri-app] t4 readback crtc=%u fb=%u mode_valid=%u %ux%u\n",
               cr.crtc_id, cr.fb_id, cr.mode_valid, cr.mode.hdisplay, cr.mode.vdisplay);
        CHECK(cr.mode_valid && cr.fb_id == fb.fb_id, "committed state did not stick");
        CHECK(cr.mode.hdisplay == w && cr.mode.vdisplay == h, "committed mode differs");
    }

    // a page flip on the same crtc must deliver its vblank event
    struct drm_mode_crtc_page_flip pf;
    memset(&pf, 0, sizeof pf);
    pf.crtc_id = crtc; pf.fb_id = fb.fb_id; pf.flags = 1 /* EVENT */; pf.user_data = 0x4A4A4A4Aull;
    int fr = ioctl(fd, IOCTL_PAGE_FLIP, &pf);
    CHECK(fr == 0, "PAGE_FLIP errno %d", errno);
    if (!fr) {
        struct pollfd pfd = { fd, POLLIN, 0 };
        int p = poll(&pfd, 1, 3000);
        struct drm_event_vblank ev;
        memset(&ev, 0, sizeof ev);
        long rr = p > 0 ? read(fd, &ev, sizeof ev) : -1;
        printf("[dri-app] t4 flip event poll=%d read=%ld type=%u user_data=0x%llx\n",
               p, rr, ev.type, (unsigned long long)ev.user_data);
        CHECK(rr == (long)sizeof ev, "no flip event (read %ld)", rr);
        CHECK(ev.type == 2 && ev.user_data == 0x4A4A4A4Aull, "flip event payload");
    }

    // leave the output as it was found: commit it off (a state change, so it
    // needs ALLOW_MODESET too)
    r = atomic_set(fd, crtc, conn, plane, 0, 0, w, h, 0x0400, 0, NO_IN_FENCE);
    printf("[dri-app] t4 atomic disable -> %d\n", r);
    CHECK(r == 0, "atomic disable %d", r);
    if (!r) {
        struct drm_mode_crtc cr;
        memset(&cr, 0, sizeof cr);
        cr.crtc_id = crtc;
        if (!ioctl(fd, IOCTL_GETCRTC, &cr))
            CHECK(!cr.mode_valid, "crtc still active after disable");
    }

    unsigned int fbid = fb.fb_id;
    CHECK(ioctl(fd, IOCTL_RMFB, &fbid) == 0, "RMFB errno %d", errno);
    if (px != MAP_FAILED) munmap(px, cd.size);
    struct drm_mode_destroy_dumb d = { cd.handle };
    CHECK(ioctl(fd, IOCTL_DESTROY_DUMB, &d) == 0, "DESTROY_DUMB errno %d", errno);
    close(fd);
    printf("[dri-app] t4 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 5 exports a dumb buffer as a dma-buf and imports it again as a second gem
// handle. this exercises the container's export path through the cfd table.
static void test5(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open errno %d", errno);
    if (fd < 0) { printf("[dri-app] t5 FAIL fail=1\n"); return; }

    struct drm_mode_create_dumb c;
    memset(&c, 0, sizeof c);
    c.width = 256; c.height = 16; c.bpp = 32;
    CHECK(ioctl(fd, IOCTL_CREATE_DUMB, &c) == 0, "CREATE_DUMB errno %d", errno);
    struct drm_mode_map_dumb m;
    memset(&m, 0, sizeof m);
    m.handle = c.handle;
    CHECK(ioctl(fd, IOCTL_MAP_DUMB, &m) == 0, "MAP_DUMB errno %d", errno);
    uint32_t *p = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
    CHECK(p != MAP_FAILED, "mmap errno %d", errno);
    if (p == MAP_FAILED) { close(fd); printf("[dri-app] t5 FAIL fail=%d\n", g_fail - g0); return; }
    for (size_t i = 0; i < c.size / 4; i++)
        p[i] = 0xA5A50000u | (uint32_t)i;

    struct drm_prime_handle ph;
    memset(&ph, 0, sizeof ph);
    ph.handle = c.handle;
    ph.fd = -1;
    CHECK(ioctl(fd, IOCTL_PRIME_H2F, &ph) == 0, "PRIME_H2F errno %d", errno);
    printf("[dri-app] t5 exported handle=%u -> dma-buf fd=%d\n", c.handle, ph.fd);
    CHECK(ph.fd >= 0, "export gave no fd");
    if (ph.fd >= 0) {
        // the same pages behind the dma-buf fd
        uint32_t *q = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, ph.fd, 0);
        CHECK(q != MAP_FAILED, "dma-buf mmap errno %d", errno);
        if (q != MAP_FAILED) {
            size_t n = c.size / 4;
            CHECK(q[0] == p[0] && q[n - 1] == p[n - 1], "dma-buf does not see the data");
            q[0] = 0x1234ABCDu;
            CHECK(p[0] == 0x1234ABCDu, "dma-buf writes are not shared");
            munmap(q, c.size);
        }

        // import it back: a handle for this file's object. drm_gem_prime_fd_to_
        // handle looks the dma-buf up in the file's prime table first, so a
        // round trip of our own export answers the same handle - that is the
        // documented behavior, not a new object.
        struct drm_prime_handle ih;
        memset(&ih, 0, sizeof ih);
        ih.fd = ph.fd;
        ih.handle = 0;
        CHECK(ioctl(fd, IOCTL_PRIME_F2H, &ih) == 0, "PRIME_F2H errno %d", errno);
        printf("[dri-app] t5 imported dma-buf -> handle=%u (exported %u)\n", ih.handle, c.handle);
        CHECK(ih.handle == c.handle, "round trip did not answer the same handle");
        if (ih.handle) {
            // the imported handle maps to the same memory
            struct drm_mode_map_dumb i2;
            memset(&i2, 0, sizeof i2);
            i2.handle = ih.handle;
            CHECK(ioctl(fd, IOCTL_MAP_DUMB, &i2) == 0, "MAP_DUMB on the imported handle errno %d", errno);
            uint32_t *r = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, i2.offset);
            CHECK(r != MAP_FAILED, "imported mmap errno %d", errno);
            if (r != MAP_FAILED) {
                CHECK(r[0] == 0x1234ABCDu, "imported handle is another object");
                munmap(r, c.size);
            }
            // and it is a usable framebuffer, what a compositor does with it
            struct drm_mode_fb_cmd2 fb;
            memset(&fb, 0, sizeof fb);
            fb.width = c.width; fb.height = c.height; fb.pixel_format = 0x34325258u;
            fb.handles[0] = ih.handle; fb.pitches[0] = c.pitch;
            CHECK(ioctl(fd, IOCTL_ADDFB2, &fb) == 0, "ADDFB2 on the imported handle errno %d", errno);
            if (fb.fb_id) {
                unsigned int fbid = fb.fb_id;
                ioctl(fd, IOCTL_RMFB, &fbid);
            }
            // hostile: a bogus fd must be refused, not accepted
            struct drm_prime_handle bad;
            memset(&bad, 0, sizeof bad);
            bad.fd = 99999;
            errno = 0;
            CHECK(ioctl(fd, IOCTL_PRIME_F2H, &bad) == -1 && errno == EBADF,
                  "bogus dma-buf fd errno %d", errno);
        }
        close(ph.fd);
    }
    struct drm_mode_destroy_dumb d = { c.handle };
    CHECK(ioctl(fd, IOCTL_DESTROY_DUMB, &d) == 0, "DESTROY_DUMB errno %d", errno);
    close(fd);
    printf("[dri-app] t5 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 6: syncobj, the explicit-fence surface a compositor drives
// drm_syncobj.c is linked real; this is the app half. A compositor creates a
// syncobj, signals it, exports it as an fd and hands that fd to the kernel again
// (or to another process). On the model there is no hardware fence: what this
// proves is the object lifecycle, the signal/wait plumbing, the timeline
// surface, and both fd round trips through the kernel's opaque container-fd
// bridge (a sync_file with flags=1, a drm_syncobj_file with flags=0).
#define SYNCOBJ_CREATE_SIGNALED (1u << 0)
#define SYNCOBJ_H2F_EXPORT_SYNC_FILE (1u << 0)
#define SYNCOBJ_F2H_IMPORT_SYNC_FILE (1u << 0)
#define SYNCOBJ_WAIT_FLAGS_WAIT_ALL (1u << 0)
static int syncobj_wait_now(int fd, uint32_t handle)
{
    struct drm_syncobj_wait w;
    uint32_t h = handle;
    memset(&w, 0, sizeof w);
    w.handles = (uint64_t)(uintptr_t)&h;
    w.count_handles = 1;
    w.flags = SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
    w.timeout_nsec = 0;
    return ioctl(fd, IOCTL_SYNCOBJ_WAIT, &w);
}
static int timeline_wait_now(int fd, uint32_t handle, uint64_t point)
{
    struct drm_syncobj_timeline_wait w;
    uint64_t h = handle, p = point;
    memset(&w, 0, sizeof w);
    w.handles = (uint64_t)(uintptr_t)&h;
    w.points = (uint64_t)(uintptr_t)&p;
    w.count_handles = 1;
    w.flags = SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
    w.timeout_nsec = 0;
    return ioctl(fd, IOCTL_SYNCOBJ_TL_WAIT, &w);
}
static void test6(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open errno %d", errno);
    if (fd < 0) { printf("[dri-app] t6 FAIL fail=1\n"); return; }

    // a syncobj, signaled: WAIT with a zero timeout must answer now
    struct drm_syncobj_create cr;
    memset(&cr, 0, sizeof cr);
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_CREATE, &cr) == 0 && cr.handle, "SYNCOBJ_CREATE errno %d", errno);
    uint32_t a = cr.handle;
    printf("[dri-app] t6 created syncobj %u\n", a);
    uint32_t tmp = a;
    struct drm_syncobj_array arr;
    memset(&arr, 0, sizeof arr);
    arr.handles = (uint64_t)(uintptr_t)&tmp;
    arr.count_handles = 1;
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_SIGNAL, &arr) == 0, "SYNCOBJ_SIGNAL errno %d", errno);
    CHECK(syncobj_wait_now(fd, a) == 0, "WAIT on a signaled obj errno %d", errno);

    // export as a sync_file (flags=1) and import it into a fresh, unsignaled
    // syncobj B: B then waits, so the fence itself crossed through the fd table.
    struct drm_syncobj_handle hf;
    memset(&hf, 0, sizeof hf);
    hf.handle = a;
    hf.flags = SYNCOBJ_H2F_EXPORT_SYNC_FILE;
    hf.fd = -1;
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_H2F, &hf) == 0, "SYNCOBJ_HANDLE_TO_FD (sync_file) errno %d", errno);
    printf("[dri-app] t6 syncobj %u -> sync_file fd %d\n", a, hf.fd);
    CHECK(hf.fd >= 0, "export gave no fd");
    if (hf.fd >= 0) {
        struct drm_syncobj_create cb;
        memset(&cb, 0, sizeof cb);
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_CREATE, &cb) == 0 && cb.handle, "SYNCOBJ_CREATE B errno %d", errno);
        struct drm_syncobj_handle ih;
        memset(&ih, 0, sizeof ih);
        ih.fd = hf.fd;
        ih.flags = SYNCOBJ_F2H_IMPORT_SYNC_FILE;
        ih.handle = cb.handle;
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_F2H, &ih) == 0, "SYNCOBJ_FD_TO_HANDLE (sync_file) errno %d", errno);
        printf("[dri-app] t6 sync_file fd %d imported into syncobj %u\n", hf.fd, cb.handle);
        CHECK(syncobj_wait_now(fd, cb.handle) == 0, "the imported fence does not wait");
        struct stat st;
        CHECK(fstat(hf.fd, &st) == 0 && S_ISREG(st.st_mode), "fstat(sync_file) mode %o", (unsigned)st.st_mode);
        int dupfd = dup(hf.fd);
        CHECK(dupfd >= 0, "dup(sync_file) errno %d", errno);
        close(hf.fd);
        if (dupfd >= 0) {
            CHECK(fcntl(dupfd, F_GETFD) >= 0, "dup'd sync_file fd unusable");
            struct drm_syncobj_handle b2;
            memset(&b2, 0, sizeof b2);
            b2.fd = hf.fd;                       // the closed number must not resolve
            b2.flags = SYNCOBJ_F2H_IMPORT_SYNC_FILE;
            b2.handle = cb.handle;
            errno = 0;
            CHECK(ioctl(fd, IOCTL_SYNCOBJ_F2H, &b2) == -1, "closed sync_file fd accepted errno %d", errno);
            close(dupfd);
        }
        struct drm_syncobj_destroy db = { cb.handle, 0 };
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_DESTROY, &db) == 0, "SYNCOBJ_DESTROY B errno %d", errno);
    }

    // the other fd kind: flags=0 exports the syncobj object itself
    // (drm_syncobj_file); FD_TO_HANDLE then answers a NEW handle for the same
    // object, which is signaled as well.
    struct drm_syncobj_handle hs;
    memset(&hs, 0, sizeof hs);
    hs.handle = a;
    hs.flags = 0;
    hs.fd = -1;
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_H2F, &hs) == 0, "SYNCOBJ_HANDLE_TO_FD (syncobj fd) errno %d", errno);
    printf("[dri-app] t6 syncobj %u -> syncobj fd %d\n", a, hs.fd);
    if (hs.fd >= 0) {
        struct drm_syncobj_handle i2;
        memset(&i2, 0, sizeof i2);
        i2.fd = hs.fd;
        i2.flags = 0;
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_F2H, &i2) == 0, "SYNCOBJ_FD_TO_HANDLE (syncobj fd) errno %d", errno);
        printf("[dri-app] t6 syncobj fd %d -> new handle %u\n", hs.fd, i2.handle);
        CHECK(i2.handle && i2.handle != a, "new handle %u (exported %u)", i2.handle, a);
        CHECK(syncobj_wait_now(fd, i2.handle) == 0, "the re-imported syncobj does not wait");
        if (i2.handle) {
            struct drm_syncobj_destroy d2 = { i2.handle, 0 };
            CHECK(ioctl(fd, IOCTL_SYNCOBJ_DESTROY, &d2) == 0, "SYNCOBJ_DESTROY (new handle) errno %d", errno);
        }
        close(hs.fd);
    }

    // a fresh syncobj made signaled at create time waits at once
    struct drm_syncobj_create cs;
    memset(&cs, 0, sizeof cs);
    cs.flags = SYNCOBJ_CREATE_SIGNALED;
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_CREATE, &cs) == 0 && cs.handle, "SYNCOBJ_CREATE signaled errno %d", errno);
    if (cs.handle) {
        CHECK(syncobj_wait_now(fd, cs.handle) == 0, "WAIT on a created-signaled obj errno %d", errno);
        struct drm_syncobj_destroy ds = { cs.handle, 0 };
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_DESTROY, &ds) == 0, "SYNCOBJ_DESTROY (signaled) errno %d", errno);
    }

    // the timeline surface: signal point 5, then QUERY reports it
    struct drm_syncobj_create ct;
    memset(&ct, 0, sizeof ct);
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_CREATE, &ct) == 0 && ct.handle, "SYNCOBJ_CREATE (timeline) errno %d", errno);
    if (ct.handle) {
        struct drm_syncobj_timeline_array ta;
        uint32_t th = ct.handle;
        uint64_t pt = 5, got = 0;
        memset(&ta, 0, sizeof ta);
        ta.handles = (uint64_t)(uintptr_t)&th;
        ta.points = (uint64_t)(uintptr_t)&pt;
        ta.count_handles = 1;
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_TL_SIGNAL, &ta) == 0, "SYNCOBJ_TIMELINE_SIGNAL errno %d", errno);
        memset(&ta, 0, sizeof ta);
        ta.handles = (uint64_t)(uintptr_t)&th;
        ta.points = (uint64_t)(uintptr_t)&got;
        ta.count_handles = 1;
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_QUERY, &ta) == 0, "SYNCOBJ_QUERY errno %d", errno);
        printf("[dri-app] t6 timeline signaled 5, query reads %llu\n", (unsigned long long)got);
        CHECK(got == 5, "timeline point read back %llu", (unsigned long long)got);
        struct drm_syncobj_destroy dt = { ct.handle, 0 };
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_DESTROY, &dt) == 0, "SYNCOBJ_DESTROY (timeline) errno %d", errno);
    }

    // RESET drops the fence. a wait with no fence submitted is -EINVAL (not a
    // timeout: nothing would ever signal it), and a new SIGNAL makes it wait.
    uint32_t hrst = a;
    struct drm_syncobj_array ra;
    memset(&ra, 0, sizeof ra);
    ra.handles = (uint64_t)(uintptr_t)&hrst;
    ra.count_handles = 1;
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_RESET, &ra) == 0, "SYNCOBJ_RESET errno %d", errno);
    errno = 0;
    CHECK(syncobj_wait_now(fd, a) == -1 && errno == EINVAL, "WAIT after RESET errno %d", errno);
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_SIGNAL, &ra) == 0, "SYNCOBJ_SIGNAL (again) errno %d", errno);
    CHECK(syncobj_wait_now(fd, a) == 0, "WAIT after re-SIGNAL errno %d", errno);

    // the timeline's own wait, and TRANSFER of A's binary fence onto point 7
    struct drm_syncobj_create ct2;
    memset(&ct2, 0, sizeof ct2);
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_CREATE, &ct2) == 0 && ct2.handle, "SYNCOBJ_CREATE (tl2) errno %d", errno);
    if (ct2.handle) {
        uint32_t t2 = ct2.handle;
        uint64_t pt5 = 5;
        struct drm_syncobj_timeline_array ta2;
        memset(&ta2, 0, sizeof ta2);
        ta2.handles = (uint64_t)(uintptr_t)&t2;
        ta2.points = (uint64_t)(uintptr_t)&pt5;
        ta2.count_handles = 1;
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_TL_SIGNAL, &ta2) == 0, "TL_SIGNAL 5 errno %d", errno);
        CHECK(timeline_wait_now(fd, t2, 5) == 0, "TIMELINE_WAIT at 5 errno %d", errno);
        errno = 0;
        CHECK(timeline_wait_now(fd, t2, 6) == -1 && errno == EINVAL,
              "TIMELINE_WAIT at 6 (unreached) errno %d", errno);
        struct drm_syncobj_transfer tr;
        memset(&tr, 0, sizeof tr);
        tr.src_handle = a;
        tr.dst_handle = t2;
        tr.dst_point = 7;
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_TRANSFER, &tr) == 0, "SYNCOBJ_TRANSFER errno %d", errno);
        uint64_t got7 = 0;
        struct drm_syncobj_timeline_array qa;
        memset(&qa, 0, sizeof qa);
        qa.handles = (uint64_t)(uintptr_t)&t2;
        qa.points = (uint64_t)(uintptr_t)&got7;
        qa.count_handles = 1;
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_QUERY, &qa) == 0 && got7 == 7,
              "query after transfer reads %llu", (unsigned long long)got7);
        CHECK(timeline_wait_now(fd, t2, 7) == 0, "TIMELINE_WAIT at 7 after transfer errno %d", errno);
        struct drm_syncobj_destroy dt2 = { ct2.handle, 0 };
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_DESTROY, &dt2) == 0, "SYNCOBJ_DESTROY (tl2) errno %d", errno);
    }

    // hostile: a bad handle and a bad fd must be refused, and the interface
    // must still serve afterwards
    uint32_t badh = 0xFFFF;
    errno = 0;
    CHECK(syncobj_wait_now(fd, badh) == -1 && (errno == ENOENT || errno == EINVAL),
          "bad syncobj wait errno %d", errno);
    struct drm_syncobj_handle bs;
    memset(&bs, 0, sizeof bs);
    bs.fd = 99999;
    bs.flags = SYNCOBJ_F2H_IMPORT_SYNC_FILE;
    bs.handle = a;
    errno = 0;
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_F2H, &bs) == -1, "bad syncobj fd accepted errno %d", errno);
    struct drm_syncobj_handle bh;
    memset(&bh, 0, sizeof bh);
    bh.handle = badh;
    bh.flags = SYNCOBJ_H2F_EXPORT_SYNC_FILE;
    bh.fd = -1;
    errno = 0;
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_H2F, &bh) == -1, "bad syncobj handle accepted errno %d", errno);

    struct drm_syncobj_destroy du = { a, 0 };
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_DESTROY, &du) == 0, "SYNCOBJ_DESTROY errno %d", errno);
    struct drm_version v;
    memset(&v, 0, sizeof v);
    CHECK(ioctl(fd, IOCTL_VERSION, &v) == 0, "interface alive after the hostile cases");
    close(fd);
    printf("[dri-app] t6 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 7: a real i915 GEM object, not the dumb helper
// The first thing Mesa does on a rendered node: GEM_CREATE, a mmap offset, mmap,
// a second mapping of the same pages, GEM_CLOSE. The object is system memory
// (shmem), so it works with the GT wedged; the legacy GEM_MMAP ioctl is gone on
// gen12+, which is checked as a fact rather than worked around.
static void test7(void)
{
    int g0 = g_fail;
    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0, "open renderD128 -> %d errno %d", fd, errno);
    if (fd < 0) { printf("[dri-app] t7 FAIL fail=1\n"); return; }

    struct drm_i915_gem_create c;
    memset(&c, 0, sizeof c);
    c.size = 16384;
    CHECK(ioctl(fd, IOCTL_I915_GEM_CREATE, &c) == 0 && c.handle, "GEM_CREATE errno %d", errno);
    printf("[dri-app] t7 gem create handle=%u size=%llu\n", c.handle, (unsigned long long)c.size);
    CHECK(c.size >= 16384 && (c.size & 4095) == 0, "GEM_CREATE size %llu", (unsigned long long)c.size);
    if (c.handle) {
        // gen12+ removed the legacy mmap ioctl (ARL is graphics 12.70)
        struct drm_i915_gem_mmap lm;
        memset(&lm, 0, sizeof lm);
        lm.handle = c.handle; lm.size = 4096;
        errno = 0;
        CHECK(ioctl(fd, IOCTL_I915_GEM_MMAP, &lm) == -1 && errno == EOPNOTSUPP,
              "legacy GEM_MMAP errno %d", errno);

        struct drm_i915_gem_mmap_offset mo;
        memset(&mo, 0, sizeof mo);
        mo.handle = c.handle;
        mo.flags = 2;                       // I915_MMAP_OFFSET_WB
        CHECK(ioctl(fd, IOCTL_I915_GEM_MMAP_OFFSET, &mo) == 0 && mo.offset,
              "GEM_MMAP_OFFSET errno %d", errno);
        uint32_t *p = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mo.offset);
        CHECK(p != MAP_FAILED, "gem mmap errno %d", errno);
        if (p != MAP_FAILED) {
            size_t n = c.size / 4;
            for (size_t i = 0; i < n; i++)
                p[i] = 0x5A5A0000u | (uint32_t)i;
            uint32_t *q = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mo.offset);
            CHECK(q != MAP_FAILED && q[0] == p[0] && q[n - 1] == p[n - 1],
                  "second gem mapping does not share the pages");
            if (q != MAP_FAILED) munmap(q, c.size);
            munmap(p, c.size);
        }
        // a KMS ioctl on a render-node fd is refused: no DRM master, and a
        // gem handle only exists in the file that created it, so a compositor
        // makes the object on the primary fd it also ADDFB2s through.
        struct drm_mode_fb_cmd2 fb;
        memset(&fb, 0, sizeof fb);
        fb.width = 64; fb.height = 64; fb.pixel_format = 0x34325258u;   // XRGB8888
        fb.handles[0] = c.handle;
        fb.pitches[0] = 256;
        errno = 0;
        CHECK(ioctl(fd, IOCTL_ADDFB2, &fb) == -1 && errno == EACCES,
              "ADDFB2 on the render node errno %d", errno);
        struct drm_gem_close cl = { c.handle, 0 };
        CHECK(ioctl(fd, IOCTL_GEM_CLOSE, &cl) == 0, "GEM_CLOSE errno %d", errno);
        memset(&mo, 0, sizeof mo);
        mo.handle = c.handle; mo.flags = 2;
        errno = 0;
        CHECK(ioctl(fd, IOCTL_I915_GEM_MMAP_OFFSET, &mo) == -1 && errno == ENOENT,
              "closed gem handle errno %d", errno);
    }
    memset(&c, 0, sizeof c);
    errno = 0;
    CHECK(ioctl(fd, IOCTL_I915_GEM_CREATE, &c) == -1 && errno == EINVAL,
          "zero-size GEM_CREATE errno %d", errno);

    // the compositor path: GEM_CREATE and ADDFB2 through the SAME primary fd
    // (linear XRGB8888, 64-byte-aligned pitch), then RMFB + GEM_CLOSE.
    int cf = open_card();
    CHECK(cf >= 0, "open card0 for the fb path -> %d errno %d", cf, errno);
    if (cf >= 0) {
        struct drm_i915_gem_create cc;
        memset(&cc, 0, sizeof cc);
        cc.size = 16384;
        CHECK(ioctl(cf, IOCTL_I915_GEM_CREATE, &cc) == 0 && cc.handle,
              "GEM_CREATE on card0 errno %d", errno);
        if (cc.handle) {
            struct drm_mode_fb_cmd2 fb;
            memset(&fb, 0, sizeof fb);
            fb.width = 64; fb.height = 64; fb.pixel_format = 0x34325258u;   // XRGB8888
            fb.handles[0] = cc.handle;
            fb.pitches[0] = 256;
            CHECK(ioctl(cf, IOCTL_ADDFB2, &fb) == 0 && fb.fb_id,
                  "ADDFB2 on a gem handle errno %d", errno);
            if (fb.fb_id) {
                unsigned int fbid = fb.fb_id;
                CHECK(ioctl(cf, IOCTL_RMFB, &fbid) == 0, "RMFB errno %d", errno);
            }
            struct drm_gem_close ccl = { cc.handle, 0 };
            CHECK(ioctl(cf, IOCTL_GEM_CLOSE, &ccl) == 0, "GEM_CLOSE on card0 errno %d", errno);
        }
        close(cf);
    }

    // QUERY MEMORY_REGIONS: the two-phase length/data protocol Mesa init uses.
    // this is static device info, not a GT command, so it works when wedged.
    struct drm_i915_query_item qi;
    struct drm_i915_query qq;
    memset(&qi, 0, sizeof qi);
    qi.query_id = 4;                        // I915_QUERY_MEMORY_REGIONS
    memset(&qq, 0, sizeof qq);
    qq.num_items = 1;
    qq.items_ptr = (uint64_t)(uintptr_t)&qi;
    int qr = ioctl(fd, IOCTL_I915_QUERY, &qq);
    printf("[dri-app] t7 QUERY memregions size r=%d len=%d\n", qr, qi.length);
    CHECK(qr == 0 && qi.length >= 16, "QUERY length r=%d len=%d errno %d", qr, qi.length, errno);
    if (qr == 0 && qi.length >= 16) {
        char *blob = fresh((size_t)qi.length);
        CHECK(blob != NULL, "query blob alloc");
        if (blob) {
            struct drm_i915_query_memory_regions *mrs = (void *)blob;
            qi.data_ptr = (uint64_t)(uintptr_t)blob;
            qr = ioctl(fd, IOCTL_I915_QUERY, &qq);
            printf("[dri-app] t7 QUERY regions r=%d n=%u\n", qr, mrs->num_regions);
            CHECK(qr == 0 && mrs->num_regions >= 1, "QUERY regions r=%d n=%u errno %d",
                  qr, mrs->num_regions, errno);
            int sys = 0;
            for (uint32_t i = 0; i < mrs->num_regions && i < 8; i++)
                if (mrs->regions[i].region.memory_class == 0 &&   // I915_MEMORY_CLASS_SYSTEM
                    mrs->regions[i].probed_size)
                    sys++;
            CHECK(sys >= 1, "no system memory region in %u reported", mrs->num_regions);
        }
    }

    close(fd);
    printf("[dri-app] t7 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 8 registers an eventfd on a syncobj point. the fence may signal it after
// the ioctl or after close, and the bridge carries that reference.
static uint64_t evfd_read(int efd)
{
    uint64_t v = 0;
    if (read(efd, &v, 8) != 8)
        return 0x8000000000000000ull;   // sentinel: not readable
    return v;
}
static void test8(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open card0 -> %d errno %d", fd, errno);
    if (fd < 0) { printf("[dri-app] t8 FAIL fail=1\n"); return; }

    struct drm_syncobj_create cr;
    memset(&cr, 0, sizeof cr);
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_CREATE, &cr) == 0 && cr.handle, "SYNCOBJ_CREATE errno %d", errno);
    printf("[dri-app] t8 created syncobj %u\n", cr.handle);
    if (!cr.handle) { close(fd); printf("[dri-app] t8 FAIL fail=1\n"); return; }

    // an eventfd registered on point 0 must be signaled when the fence is reached
    int efd = eventfd(0, EFD_NONBLOCK);
    CHECK(efd >= 0, "eventfd errno %d", errno);
    if (efd >= 0) {
        struct drm_syncobj_eventfd ev;
        memset(&ev, 0, sizeof ev);
        ev.handle = cr.handle;
        ev.fd = efd;
        ev.point = 0;
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_EVENTFD, &ev) == 0, "SYNCOBJ_EVENTFD errno %d", errno);
        printf("[dri-app] t8 registered eventfd %d on syncobj %u\n", efd, cr.handle);

        // the syncobj has no fence yet: nothing was signaled
        errno = 0;
        uint64_t before = evfd_read(efd);
        CHECK(before == 0x8000000000000000ull && (errno == EAGAIN || errno == EWOULDBLOCK),
              "eventfd readable before the fence was set (errno %d)", errno);

        // signaling the syncobj reaches the fence: the handler must fire the eventfd
        struct drm_syncobj_array arr;
        uint32_t ha = cr.handle;
        memset(&arr, 0, sizeof arr);
        arr.handles = (uint64_t)(uintptr_t)&ha;
        arr.count_handles = 1;
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_SIGNAL, &arr) == 0, "SYNCOBJ_SIGNAL errno %d", errno);
        uint64_t after = evfd_read(efd);
        printf("[dri-app] t8 eventfd counter after signal = %llu\n", (unsigned long long)after);
        CHECK(after == 1, "eventfd counter %llu after the fence (want 1)", (unsigned long long)after);

        // the registration is one-shot: upstream removes the ev_fd entry when it fires
        // (syncobj_eventfd_entry_func -> syncobj_eventfd_entry_free), so a second
        // signal reaches nobody and the eventfd stays unreadable.
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_SIGNAL, &arr) == 0, "SYNCOBJ_SIGNAL (again) errno %d", errno);
        errno = 0;
        uint64_t after2 = evfd_read(efd);
        CHECK(after2 == 0x8000000000000000ull && (errno == EAGAIN || errno == EWOULDBLOCK),
              "eventfd readable after a second signal (%llu): the entry is not one-shot",
              (unsigned long long)after2);

        // hostile: a bad handle and a bad fd are refused, the interface stays alive
        struct drm_syncobj_eventfd bad;
        memset(&bad, 0, sizeof bad);
        bad.handle = 0xFFFF;
        bad.fd = efd;
        errno = 0;
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_EVENTFD, &bad) == -1 && (errno == ENOENT),
              "bad handle accepted errno %d", errno);
        memset(&bad, 0, sizeof bad);
        bad.handle = cr.handle;
        bad.fd = 99999;
        errno = 0;
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_EVENTFD, &bad) == -1 && (errno == EBADF || errno == EINVAL),
              "bad fd accepted errno %d", errno);
        close(efd);
        struct drm_version v;
        memset(&v, 0, sizeof v);
        CHECK(ioctl(fd, IOCTL_VERSION, &v) == 0, "interface alive after the hostile cases");
    }

    struct drm_syncobj_destroy du = { cr.handle, 0 };
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_DESTROY, &du) == 0, "SYNCOBJ_DESTROY errno %d", errno);
    close(fd);
    printf("[dri-app] t8 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 9 imports a sync_file through IN_FENCE_FD. the fd number exists only in
// the property value, so fget resolves it in the caller's table.
static void test9(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open errno %d", errno);
    if (fd < 0) { printf("[dri-app] t9 FAIL fail=1\n"); return; }

    struct free_output o;
    int prc = pick_free_output(fd, "t9", &o);
    if (prc == -1) {
        close(fd);
        printf("[dri-app] t9 PASS fail=0 (skipped)\n");
        return;
    }
    if (prc < 0) { close(fd); printf("[dri-app] t9 FAIL fail=%d\n", g_fail - g0); return; }
    uint32_t crtc = o.crtc, conn = o.conn, plane = o.plane, w = o.w, h = o.h;

    struct drm_mode_create_dumb cd;
    struct drm_mode_fb_cmd2 fb;
    struct drm_mode_create_blob cb;
    uint32_t *px = MAP_FAILED;
    if (make_fb_and_mode(fd, &o, &cd, &fb, &cb, &px) < 0) {
        close(fd);
        printf("[dri-app] t9 FAIL fail=%d\n", g_fail - g0);
        return;
    }

    // the fence a renderer would hand over: a signaled syncobj exported as a
    // sync_file. exporting it is test 6's path; here it becomes the ioctl ARG.
    struct drm_syncobj_create cr;
    memset(&cr, 0, sizeof cr);
    cr.flags = SYNCOBJ_CREATE_SIGNALED;
    CHECK(ioctl(fd, IOCTL_SYNCOBJ_CREATE, &cr) == 0 && cr.handle, "SYNCOBJ_CREATE errno %d", errno);
    struct drm_syncobj_handle hf;
    memset(&hf, 0, sizeof hf);
    hf.handle = cr.handle;
    hf.flags = SYNCOBJ_H2F_EXPORT_SYNC_FILE;
    hf.fd = -1;
    int have_file = cr.handle && ioctl(fd, IOCTL_SYNCOBJ_H2F, &hf) == 0 && hf.fd >= 0;
    CHECK(have_file, "SYNCOBJ_HANDLE_TO_FD (sync_file) errno %d", errno);
    if (have_file)
        printf("[dri-app] t9 sync_file fd %d will be the IN_FENCE_FD\n", hf.fd);

    // the modeset with the in-fence: TEST_ONLY first (it must validate the
    // fence, not apply it), then the real commit. the fence is signaled, so the
    // commit's fence wait (i915: intel_atomic_commit_fence_wait) returns at once.
    int r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0500, 0,
                       have_file ? hf.fd : -1);
    printf("[dri-app] t9 TEST_ONLY with IN_FENCE_FD -> %d\n", r);
    CHECK(r == 0, "TEST_ONLY with an in-fence %d", r);

    r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0400, 0,
                   have_file ? hf.fd : -1);
    printf("[dri-app] t9 atomic commit with IN_FENCE_FD -> %d\n", r);
    CHECK(r == 0, "atomic commit with an in-fence %d", r);
    if (!r) {
        struct drm_mode_crtc gcr;
        memset(&gcr, 0, sizeof gcr);
        gcr.crtc_id = crtc;
        CHECK(ioctl(fd, IOCTL_GETCRTC, &gcr) == 0, "GETCRTC errno %d", errno);
        printf("[dri-app] t9 readback crtc=%u fb=%u mode_valid=%u %ux%u\n",
               gcr.crtc_id, gcr.fb_id, gcr.mode_valid, gcr.mode.hdisplay, gcr.mode.vdisplay);
        CHECK(gcr.mode_valid && gcr.fb_id == fb.fb_id, "committed state did not stick");
    }

    // -1 means "no fence" upstream: an explicit -1 must be accepted, not refused.
    r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0500, 0, -1);
    printf("[dri-app] t9 TEST_ONLY with IN_FENCE_FD=-1 -> %d\n", r);
    CHECK(r == 0, "TEST_ONLY with an explicit -1 in-fence %d", r);

    // a dup() of the sync_file is a DIFFERENT fd number naming the same file:
    // the resolver works per fd-table entry, so this must commit too. (it also
    // keeps a reference to the file alive for the close case below.)
    int dupfd = have_file ? dup(hf.fd) : -1;
    if (dupfd >= 0) {
        r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0500, 0, dupfd);
        printf("[dri-app] t9 TEST_ONLY with a dup'd in-fence fd %d -> %d\n", dupfd, r);
        CHECK(r == 0, "TEST_ONLY with a dup'd sync_file fd %d", r);
    }

    // anything that is not a sync_file is not a fence: a plain pipe fd must be
    // refused, and a dma-buf fd too (the resolver maps it - it answers the
    // container fd of the dma-buf - but sync_file_fdget's f_op check rejects it:
    // that is the guard, and it is what this case proves). a closed number is
    // refused as well. the driver answers -EINVAL (sync_file_get_fence returned
    // NULL), never -ENOENT: the property exists.
    int pp[2];
    if (pipe(pp) == 0) {
        errno = 0;
        r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0500, 0, pp[0]);
        printf("[dri-app] t9 in-fence = a pipe fd -> %d errno %d\n", r, errno);
        CHECK(r < 0, "a pipe fd was accepted as an in-fence");
        close(pp[0]); close(pp[1]);
    }
    {
        struct drm_prime_handle ph;
        memset(&ph, 0, sizeof ph);
        ph.handle = cd.handle; ph.fd = -1;
        if (ioctl(fd, IOCTL_PRIME_H2F, &ph) == 0 && ph.fd >= 0) {
            errno = 0;
            r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0500, 0, ph.fd);
            printf("[dri-app] t9 in-fence = a dma-buf fd %d -> %d errno %d\n", ph.fd, r, errno);
            CHECK(r < 0, "a dma-buf fd was accepted as a sync_file in-fence");
            close(ph.fd);
        }
    }
    if (have_file) {
        int closed = hf.fd;
        close(closed);                 // the number does not name a sync_file
        errno = 0;
        r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0500, 0, closed);
        printf("[dri-app] t9 in-fence = closed fd %d -> %d errno %d\n", closed, r, errno);
        CHECK(r < 0, "a closed fd was accepted as an in-fence");
    }
    if (dupfd >= 0)
        close(dupfd);
    // a bad number the caller never opened, and one that is out of range
    errno = 0;
    r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0500, 0, 200);
    printf("[dri-app] t9 in-fence = unopened fd 200 -> %d errno %d\n", r, errno);
    CHECK(r < 0, "an unopened fd was accepted as an in-fence");

    // the interface is still alive after the hostile cases
    struct drm_version v;
    memset(&v, 0, sizeof v);
    CHECK(ioctl(fd, IOCTL_VERSION, &v) == 0, "interface alive after the hostile cases");

    // leave the output as it was found
    r = atomic_set(fd, crtc, conn, plane, 0, 0, w, h, 0x0400, 0, NO_IN_FENCE);
    printf("[dri-app] t9 atomic disable -> %d\n", r);
    CHECK(r == 0, "atomic disable %d", r);

    unsigned int fbid = fb.fb_id;
    CHECK(ioctl(fd, IOCTL_RMFB, &fbid) == 0, "RMFB errno %d", errno);
    if (px != MAP_FAILED) munmap(px, cd.size);
    struct drm_mode_destroy_dumb d = { cd.handle };
    CHECK(ioctl(fd, IOCTL_DESTROY_DUMB, &d) == 0, "DESTROY_DUMB errno %d", errno);
    if (cr.handle) {
        struct drm_syncobj_destroy ds = { cr.handle, 0 };
        CHECK(ioctl(fd, IOCTL_SYNCOBJ_DESTROY, &ds) == 0, "SYNCOBJ_DESTROY errno %d", errno);
    }
    close(fd);
    printf("[dri-app] t9 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 10 exports the flip-done fence through OUT_FENCE_PTR. upstream writes a
// fresh fd into the caller's pointer during the ioctl, so the kernel reserves one.
static void test10(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open errno %d", errno);
    if (fd < 0) { printf("[dri-app] t10 FAIL fail=1\n"); return; }

    struct free_output o;
    int prc = pick_free_output(fd, "t10", &o);
    if (prc == -1) {
        close(fd);
        printf("[dri-app] t10 PASS fail=0 (skipped)\n");
        return;
    }
    if (prc < 0) { close(fd); printf("[dri-app] t10 FAIL fail=%d\n", g_fail - g0); return; }
    uint32_t crtc = o.crtc, conn = o.conn, plane = o.plane, w = o.w, h = o.h;

    struct drm_mode_create_dumb cd;
    struct drm_mode_fb_cmd2 fb;
    struct drm_mode_create_blob cb;
    uint32_t *px = MAP_FAILED;
    if (make_fb_and_mode(fd, &o, &cd, &fb, &cb, &px) < 0) {
        close(fd);
        printf("[dri-app] t10 FAIL fail=%d\n", g_fail - g0);
        return;
    }

    // TEST_ONLY: prepare_signaling() returns before any fd is allocated, so the
    // only write to the pointer is the setter's put_user(-1).
    volatile int outfd = -99;
    g_atomic_out_fence = (int64_t)(uintptr_t)&outfd;
    int r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0500, 0, NO_IN_FENCE);
    g_atomic_out_fence = NO_OUT_FENCE;
    printf("[dri-app] t10 TEST_ONLY OUT_FENCE_PTR -> %d outfd=%d\n", r, outfd);
    CHECK(r == 0, "TEST_ONLY with OUT_FENCE_PTR %d", r);
    CHECK(outfd == -1, "TEST_ONLY out fence is %d, not -1", outfd);

    // the real commit: outfd must become a live fd of this process.
    outfd = -99;
    g_atomic_out_fence = (int64_t)(uintptr_t)&outfd;
    r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0400, 0, NO_IN_FENCE);
    g_atomic_out_fence = NO_OUT_FENCE;
    printf("[dri-app] t10 atomic commit OUT_FENCE_PTR -> %d outfd=%d\n", r, outfd);
    CHECK(r == 0, "atomic commit with OUT_FENCE_PTR %d", r);
    CHECK(outfd >= 3, "out fence fd %d", outfd);
    int ofd = outfd;
    if (ofd >= 0) {
        errno = 0;
        CHECK(fcntl(ofd, F_GETFD) >= 0, "the out fence is not a real fd: fcntl errno %d", errno);
        struct stat st;
        CHECK(fstat(ofd, &st) == 0, "fstat on the out fence errno %d", errno);

        // it names a sync_file: the IN_FENCE_FD import (test 9) must accept it.
        // TEST_ONLY checks the fence without waiting on it, so this is safe even
        // if the crtc's vblank has not signaled the out fence yet.
        r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0500, 0, ofd);
        printf("[dri-app] t10 the out fence as IN_FENCE_FD -> %d\n", r);
        CHECK(r == 0, "the out fence was not accepted as a sync_file in-fence %d", r);

        // a dup is the same file under another number: either survives the other's
        // close, and once both are closed the number resolves to nothing.
        int dupfd = dup(ofd);
        CHECK(dupfd >= 0, "dup(out fence) errno %d", errno);
        if (dupfd >= 0) {
            close(ofd);
            r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0500, 0, dupfd);
            printf("[dri-app] t10 dup'd out fence %d as IN_FENCE_FD -> %d\n", dupfd, r);
            CHECK(r == 0, "the dup'd out fence was not accepted %d", r);
            close(dupfd);
            errno = 0;
            r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0500, 0, dupfd);
            printf("[dri-app] t10 closed out fence %d as IN_FENCE_FD -> %d errno %d\n", dupfd, r, errno);
            CHECK(r < 0, "a closed out fence fd was accepted");
        }
    }

    // a pointer outside the caller's memory is refused by the setter's own
    // put_user(-1) (-EFAULT), and no fd is reserved.
    g_atomic_out_fence = (int64_t)0xffff800000003000ull;
    errno = 0;
    r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0500, 0, NO_IN_FENCE);
    g_atomic_out_fence = NO_OUT_FENCE;
    printf("[dri-app] t10 OUT_FENCE_PTR = kernel pointer -> %d errno %d\n", r, errno);
    CHECK(r < 0, "a kernel pointer was accepted as OUT_FENCE_PTR");

    // NULL is upstream's "no out fence": the property is accepted, no fd appears.
    g_atomic_out_fence = 0;
    r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0500, 0, NO_IN_FENCE);
    g_atomic_out_fence = NO_OUT_FENCE;
    printf("[dri-app] t10 OUT_FENCE_PTR = NULL -> %d\n", r);
    CHECK(r == 0, "a NULL out fence pointer was refused %d", r);

    // the interface is still alive after the hostile cases
    struct drm_version v;
    memset(&v, 0, sizeof v);
    CHECK(ioctl(fd, IOCTL_VERSION, &v) == 0, "interface alive after the hostile cases");

    // leave the output as it was found
    r = atomic_set(fd, crtc, conn, plane, 0, 0, w, h, 0x0400, 0, NO_IN_FENCE);
    printf("[dri-app] t10 atomic disable -> %d\n", r);
    CHECK(r == 0, "atomic disable %d", r);

    unsigned int fbid = fb.fb_id;
    CHECK(ioctl(fd, IOCTL_RMFB, &fbid) == 0, "RMFB errno %d", errno);
    if (px != MAP_FAILED) munmap(px, cd.size);
    struct drm_mode_destroy_dumb d = { cd.handle };
    CHECK(ioctl(fd, IOCTL_DESTROY_DUMB, &d) == 0, "DESTROY_DUMB errno %d", errno);
    close(fd);
    printf("[dri-app] t10 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 11: GEM_CREATE_EXT, the modern Mesa create path
// Mesa creates every buffer with DRM_IOCTL_I915_GEM_CREATE_EXT instead of the
// legacy GEM_CREATE: a size plus a chain of i915_user_extension structs. The one
// that matters on this part is MEMORY_REGIONS (a list of {class,instance}
// placements). ARL has exactly one region (SYSTEM 0:0), so a SYSTEM placement is
// accepted and DEVICE (local memory 1:0) is refused by the driver's own lookup.
// SET_PAT is valid up to max_pat_index 4 (Xe_LPG); PROTECTED_CONTENT is -ENODEV
// because CONFIG_DRM_I915_PXP=n in this family. Objects that come from
// CREATE_EXT are ordinary gem objects, so mmap and ADDFB2 work on them too.
static uint32_t create_ext(int fd, uint64_t size, void *ext, uint32_t flags)
{
    struct drm_i915_gem_create_ext ce;
    memset(&ce, 0, sizeof ce);
    ce.size = size;
    ce.flags = flags;
    ce.extensions = (uint64_t)(uintptr_t)ext;
    if (ioctl(fd, IOCTL_I915_GEM_CREATE_EXT, &ce) != 0)
        return 0;
    return ce.handle;
}

static void test11(void)
{
    int g0 = g_fail;
    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0, "open renderD128 -> %d errno %d", fd, errno);
    if (fd < 0) { printf("[dri-app] t11 FAIL fail=1\n"); return; }

    // 1. no extensions: the same object legacy GEM_CREATE makes, and it maps
    struct drm_i915_gem_create_ext ce;
    memset(&ce, 0, sizeof ce);
    ce.size = 16384;
    errno = 0;
    int r = ioctl(fd, IOCTL_I915_GEM_CREATE_EXT, &ce);
    CHECK(r == 0 && ce.handle, "CREATE_EXT (no ext) errno %d", errno);
    printf("[dri-app] t11 no-ext handle=%u size=%llu\n", ce.handle, (unsigned long long)ce.size);
    CHECK(ce.size >= 16384 && (ce.size & 4095) == 0, "CREATE_EXT size %llu", (unsigned long long)ce.size);
    if (ce.handle) {
        struct drm_i915_gem_mmap_offset mo;
        memset(&mo, 0, sizeof mo);
        mo.handle = ce.handle; mo.flags = 2;    // I915_MMAP_OFFSET_WB
        errno = 0;
        CHECK(ioctl(fd, IOCTL_I915_GEM_MMAP_OFFSET, &mo) == 0, "CREATE_EXT MMAP_OFFSET errno %d", errno);
        uint32_t *p = mmap(NULL, ce.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mo.offset);
        CHECK(p != MAP_FAILED, "CREATE_EXT mmap errno %d", errno);
        if (p != MAP_FAILED) {
            p[0] = 0x1234abcdu; p[ce.size / 4 - 1] = 0xdeadbeefu;
            CHECK(p[0] == 0x1234abcdu && p[ce.size / 4 - 1] == 0xdeadbeefu,
                  "CREATE_EXT object readback");
            munmap(p, ce.size);
        }
        struct drm_gem_close cl = { ce.handle, 0 };
        CHECK(ioctl(fd, IOCTL_GEM_CLOSE, &cl) == 0, "CREATE_EXT GEM_CLOSE errno %d", errno);
    }

    // 2. an explicit SYSTEM (0:0) placement: what Mesa asks for on an iGPU
    struct drm_i915_gem_memory_class_instance regions[2];
    memset(regions, 0, sizeof regions);
    struct drm_i915_gem_create_ext_memory_regions mr;
    memset(&mr, 0, sizeof mr);
    mr.base.name = 0;                       // I915_GEM_CREATE_EXT_MEMORY_REGIONS
    mr.num_regions = 1;
    mr.regions = (uint64_t)(uintptr_t)regions;
    errno = 0;
    uint32_t h = create_ext(fd, 16384, &mr, 0);
    CHECK(h != 0, "CREATE_EXT SYSTEM placement errno %d", errno);
    if (h) { struct drm_gem_close cl = { h, 0 }; CHECK(ioctl(fd, IOCTL_GEM_CLOSE, &cl) == 0, "close placement obj errno %d", errno); }

    // 3. a DEVICE (local memory 1:0) placement has no region on this part
    regions[0].memory_class = 1; regions[0].memory_instance = 0;
    errno = 0;
    CHECK(create_ext(fd, 16384, &mr, 0) == 0 && errno == EINVAL,
          "CREATE_EXT LMEM placement errno %d", errno);

    // 4. duplicate placements are refused
    regions[0].memory_class = 0;
    regions[1].memory_class = 0;
    mr.num_regions = 2;
    errno = 0;
    CHECK(create_ext(fd, 16384, &mr, 0) == 0 && errno == EINVAL,
          "CREATE_EXT duplicate placement errno %d", errno);

    // 5. an empty region list is refused
    mr.num_regions = 0;
    errno = 0;
    CHECK(create_ext(fd, 16384, &mr, 0) == 0 && errno == EINVAL,
          "CREATE_EXT zero regions errno %d", errno);

    // 6. more regions than the driver's table holds is refused
    mr.num_regions = 100;
    errno = 0;
    CHECK(create_ext(fd, 16384, &mr, 0) == 0 && errno == EINVAL,
          "CREATE_EXT 100 regions errno %d", errno);
    mr.num_regions = 1;

    // 7. an unknown extension name is refused
    mr.base.name = 99;
    errno = 0;
    CHECK(create_ext(fd, 16384, &mr, 0) == 0 && errno == EINVAL,
          "CREATE_EXT unknown ext errno %d", errno);
    mr.base.name = 0;

    // 8. the extension's own flags are MBZ
    mr.base.flags = 1;
    errno = 0;
    CHECK(create_ext(fd, 16384, &mr, 0) == 0 && errno == EINVAL,
          "CREATE_EXT ext flags errno %d", errno);
    mr.base.flags = 0;

    // 9. SET_PAT: 0 is valid (max_pat_index 4 on Xe_LPG), 5 is not
    struct drm_i915_gem_create_ext_set_pat pat;
    memset(&pat, 0, sizeof pat);
    pat.base.name = 2;                      // I915_GEM_CREATE_EXT_SET_PAT
    pat.pat_index = 0;
    errno = 0;
    h = create_ext(fd, 4096, &pat, 0);
    CHECK(h != 0, "CREATE_EXT SET_PAT 0 errno %d", errno);
    if (h) { struct drm_gem_close cl = { h, 0 }; CHECK(ioctl(fd, IOCTL_GEM_CLOSE, &cl) == 0, "close pat obj errno %d", errno); }
    pat.pat_index = 5;
    errno = 0;
    CHECK(create_ext(fd, 4096, &pat, 0) == 0 && errno == EINVAL,
          "CREATE_EXT SET_PAT 5 errno %d", errno);

    // 10. protected content needs PXP, which this family disables
    struct drm_i915_gem_create_ext_protected_content pc;
    memset(&pc, 0, sizeof pc);
    pc.base.name = 1;                       // I915_GEM_CREATE_EXT_PROTECTED_CONTENT
    errno = 0;
    CHECK(create_ext(fd, 4096, &pc, 0) == 0 && errno == ENODEV,
          "CREATE_EXT protected content errno %d", errno);

    // 11. NEEDS_CPU_ACCESS contradicts a single SYSTEM placement
    errno = 0;
    CHECK(create_ext(fd, 16384, &mr, 1 /* I915_GEM_CREATE_EXT_FLAG_NEEDS_CPU_ACCESS */) == 0 &&
          errno == EINVAL, "CREATE_EXT needs-cpu single placement errno %d", errno);

    // 12. a chain of two extensions is applied to one object
    pat.pat_index = 0;
    mr.base.next_extension = (uint64_t)(uintptr_t)&pat.base;
    errno = 0;
    h = create_ext(fd, 4096, &mr, 0);
    CHECK(h != 0, "CREATE_EXT chained ext errno %d", errno);
    if (h) { struct drm_gem_close cl = { h, 0 }; CHECK(ioctl(fd, IOCTL_GEM_CLOSE, &cl) == 0, "close chained obj errno %d", errno); }
    mr.base.next_extension = 0;
    close(fd);

    // the compositor shape end to end: CREATE_EXT then ADDFB2 on the SAME
    // primary fd, as Mesa+GBM do instead of the legacy GEM_CREATE.
    int cf = open_card();
    CHECK(cf >= 0, "open card0 -> %d errno %d", cf, errno);
    if (cf >= 0) {
        errno = 0;
        h = create_ext(cf, 16384, &mr, 0);
        CHECK(h != 0, "CREATE_EXT on card0 errno %d", errno);
        if (h) {
            struct drm_mode_fb_cmd2 fb;
            memset(&fb, 0, sizeof fb);
            fb.width = 64; fb.height = 64; fb.pixel_format = 0x34325258u;   // XRGB8888
            fb.handles[0] = h; fb.pitches[0] = 256;
            CHECK(ioctl(cf, IOCTL_ADDFB2, &fb) == 0 && fb.fb_id,
                  "ADDFB2 on a CREATE_EXT object errno %d", errno);
            if (fb.fb_id) {
                unsigned int f = fb.fb_id;
                CHECK(ioctl(cf, IOCTL_RMFB, &f) == 0, "RMFB errno %d", errno);
            }
            struct drm_gem_close cl = { h, 0 };
            CHECK(ioctl(cf, IOCTL_GEM_CLOSE, &cl) == 0, "GEM_CLOSE on card0 errno %d", errno);
        }
        close(cf);
    }

    printf("[dri-app] t11 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 12: the property blobs a compositor reads
// Before it can choose a format/modifier or a mode, a compositor enumerates the
// connector and plane properties and reads the BLOB values: the connector's
// EDID and the plane's IN_FORMATS. It also passes modes as blob ids
// (CREATEBLOB) and reads them back with GETPROPBLOB. This is the DRM property
// store in the container; the model has no monitor on DDC, so the EDID property
// exists but may carry no blob (value 0) - that is a pass, not a failure.
static int read_blob(int fd, uint32_t id, void *buf, uint32_t cap, uint32_t *len)
{
    struct drm_mode_get_blob gb;
    memset(&gb, 0, sizeof gb);
    gb.blob_id = id;
    if (ioctl(fd, IOCTL_GETPROPBLOB, &gb) != 0)
        return -1;
    *len = gb.length;
    if (gb.length == 0)
        return 0;
    if (gb.length > cap)
        return -2;
    gb.data = (uint64_t)(uintptr_t)buf;
    if (ioctl(fd, IOCTL_GETPROPBLOB, &gb) != 0)
        return -1;
    return 0;
}

static void test12(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open card0 errno %d", errno);
    if (fd < 0) { printf("[dri-app] t12 FAIL fail=1\n"); return; }

    struct drm_set_client_cap cap = { 2 /* UNIVERSAL_PLANES */, 1 };
    CHECK(ioctl(fd, IOCTL_SET_CLIENT_CAP, &cap) == 0, "SET_CLIENT_CAP planes errno %d", errno);
    cap.capability = 3;                     // ATOMIC
    CHECK(ioctl(fd, IOCTL_SET_CLIENT_CAP, &cap) == 0, "SET_CLIENT_CAP atomic errno %d", errno);

    struct drm_mode_card_res res;
    memset(&res, 0, sizeof res);
    CHECK(ioctl(fd, IOCTL_GETRESOURCES, &res) == 0, "GETRESOURCES errno %d", errno);
    uint32_t *page = fresh(8 * 4096);
    CHECK(page != NULL, "mmap page");
    if (!page) { close(fd); printf("[dri-app] t12 FAIL fail=1\n"); return; }
    uint32_t *crtcs = page, *conns = page + 256, *encs = page + 512, *planes = page + 1024;
    res.crtc_id_ptr = (uintptr_t)crtcs; res.connector_id_ptr = (uintptr_t)conns;
    res.encoder_id_ptr = (uintptr_t)encs;
    CHECK(ioctl(fd, IOCTL_GETRESOURCES, &res) == 0, "GETRESOURCES fill errno %d", errno);
    CHECK(res.count_connectors >= 1, "no connector");

    // connector properties, incl. EDID (a blob value)
    struct drm_mode_get_connector gc;
    memset(&gc, 0, sizeof gc);
    gc.connector_id = conns[0];
    CHECK(ioctl(fd, IOCTL_GETCONNECTOR, &gc) == 0, "GETCONNECTOR counts errno %d", errno);
    struct drm_mode_modeinfo *modes = fresh(128 * sizeof *modes);
    uint32_t *props = fresh(128 * 4);
    uint64_t *pvals = fresh(128 * 8);
    uint32_t *encl = fresh(128 * 4);
    CHECK(modes && props && pvals && encl, "connector buffers");
    if (modes && props && pvals && encl) {
        gc.modes_ptr = (uintptr_t)modes; gc.props_ptr = (uintptr_t)props;
        gc.prop_values_ptr = (uintptr_t)pvals; gc.encoders_ptr = (uintptr_t)encl;
        gc.count_modes = 128; gc.count_props = 128; gc.count_encoders = 128;
        CHECK(ioctl(fd, IOCTL_GETCONNECTOR, &gc) == 0, "GETCONNECTOR fill errno %d", errno);
        int edid_seen = 0;
        uint64_t edid_blob = 0;
        uint32_t np = gc.count_props > 128 ? 128 : gc.count_props;
        for (uint32_t i = 0; i < np; i++) {
            struct drm_mode_get_property pr;
            memset(&pr, 0, sizeof pr);
            pr.prop_id = props[i];
            CHECK(ioctl(fd, IOCTL_GETPROPERTY, &pr) == 0, "GETPROPERTY %u errno %d", props[i], errno);
            CHECK(pr.name[0], "property %u has no name", props[i]);
            if (!strcmp(pr.name, "EDID")) { edid_seen = 1; edid_blob = pvals[i]; }
        }
        printf("[dri-app] t12 connector %u props=%u edid=%d blob=%llu\n", conns[0], np,
               edid_seen, (unsigned long long)edid_blob);
        CHECK(edid_seen, "connector has no EDID property");
        if (edid_blob) {
            unsigned char edid[1024];
            uint32_t len = 0;
            errno = 0;
            int rb = read_blob(fd, (uint32_t)edid_blob, edid, sizeof edid, &len);
            CHECK(rb == 0 && (len == 128 || len == 256), "EDID blob r=%d len=%u errno %d",
                  rb, len, errno);
            printf("[dri-app] t12 EDID blob len=%u\n", len);
            if (rb == 0 && (len == 128 || len == 256)) {
                // a real EDID starts with the 8-byte header and each 128-byte
                // block sums to 0 mod 256
                static const unsigned char magic[8] =
                    { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
                CHECK(!memcmp(edid, magic, 8), "EDID header magic wrong");
                unsigned sum = 0;
                for (uint32_t i = 0; i < len; i++) sum += edid[i];
                CHECK((sum & 0xff) == 0, "EDID checksum wrong (%u)", sum & 0xff);
            }
        } else {
            printf("[dri-app] t12 EDID property present, no blob (model has no DDC monitor)\n");
        }
    }

    // plane properties: IN_FORMATS is the blob every compositor reads
    struct drm_mode_get_plane_res prs;
    memset(&prs, 0, sizeof prs);
    CHECK(ioctl(fd, IOCTL_PLANE_RES, &prs) == 0, "PLANE_RES errno %d", errno);
    prs.plane_id_ptr = (uintptr_t)planes;
    CHECK(ioctl(fd, IOCTL_PLANE_RES, &prs) == 0, "PLANE_RES fill errno %d", errno);
    CHECK(prs.count_planes >= 1, "no plane");
    if (prs.count_planes >= 1) {
        // the format list a compositor scans for its XRGB8888 scanout format
        uint32_t fmts[128];
        struct drm_mode_get_plane gp;
        memset(&gp, 0, sizeof gp);
        gp.plane_id = planes[0];
        gp.format_type_ptr = (uintptr_t)fmts;
        gp.count_format_types = 128;
        CHECK(ioctl(fd, IOCTL_GETPLANE, &gp) == 0 && gp.count_format_types >= 1,
              "GETPLANE formats errno %d", errno);
        int has_xrgb = 0, has_argb = 0;
        for (uint32_t i = 0; i < gp.count_format_types && i < 128; i++) {
            if (fmts[i] == 0x34325258u) has_xrgb = 1;   // XRGB8888
            if (fmts[i] == 0x34325241u) has_argb = 1;   // ARGB8888
        }
        printf("[dri-app] t12 plane formats=%u xrgb=%d argb=%d\n",
               gp.count_format_types, has_xrgb, has_argb);
        CHECK(has_xrgb && has_argb, "plane does not advertise XRGB8888/ARGB8888");

        uint32_t pids[128];
        uint64_t pvs[128];
        struct drm_mode_obj_get_properties og;
        memset(&og, 0, sizeof og);
        og.obj_id = planes[0]; og.obj_type = 0xeeeeeeeeu;   // DRM_MODE_OBJECT_PLANE
        CHECK(ioctl(fd, IOCTL_OBJ_GETPROPS, &og) == 0, "OBJ_GETPROPS plane errno %d", errno);
        int informats_seen = 0;
        uint64_t informats_blob = 0;
        if (og.count_props) {
            uint32_t n = og.count_props > 128 ? 128 : og.count_props;
            og.props_ptr = (uintptr_t)pids; og.prop_values_ptr = (uintptr_t)pvs; og.count_props = n;
            CHECK(ioctl(fd, IOCTL_OBJ_GETPROPS, &og) == 0, "OBJ_GETPROPS plane fill errno %d", errno);
            for (uint32_t i = 0; i < n; i++) {
                struct drm_mode_get_property pr;
                memset(&pr, 0, sizeof pr);
                pr.prop_id = pids[i];
                if (ioctl(fd, IOCTL_GETPROPERTY, &pr))
                    continue;
                if (!strcmp(pr.name, "IN_FORMATS")) { informats_seen = 1; informats_blob = pvs[i]; }
            }
        }
        CHECK(informats_seen, "plane has no IN_FORMATS property");
        if (informats_blob) {
            unsigned char fmt[4096];
            uint32_t len = 0;
            errno = 0;
            int rb = read_blob(fd, (uint32_t)informats_blob, fmt, sizeof fmt, &len);
            printf("[dri-app] t12 IN_FORMATS r=%d len=%u\n", rb, len);
            CHECK(rb == 0 && len >= 8, "IN_FORMATS blob r=%d len=%u errno %d", rb, len, errno);
            if (rb == 0 && len >= 24) {
                // struct drm_format_modifier_blob: version, flags, count_formats,
                // formats_offset, count_modifiers, modifiers_offset, then the arrays
                uint32_t v[6];
                memcpy(v, fmt, sizeof v);
                printf("[dri-app] t12 IN_FORMATS version=%u flags=%u formats=%u off=%u mods=%u moff=%u\n",
                       v[0], v[1], v[2], v[3], v[4], v[5]);
                CHECK(v[0] == 1 && v[2] >= 1, "IN_FORMATS header version=%u formats=%u", v[0], v[2]);
                // struct drm_format_modifier is 24 bytes (u64 formats, u32 offset,
                // u32 pad, u64 modifier), not 16 - it is 8-byte aligned
                CHECK(v[3] + v[2] * 4 <= len && v[5] + v[4] * 24 <= len,
                      "IN_FORMATS offsets out of range fmt=%u+%u*4 mod=%u+%u*24 len=%u",
                      v[3], v[2], v[5], v[4], len);
            }
        }
    }

    // modes travel as blob ids: CREATEBLOB then GETPROPBLOB must round-trip
    struct drm_mode_modeinfo mode;
    memset(&mode, 0, sizeof mode);
    strcpy(mode.name, "t12-mode");
    mode.clock = 148500; mode.hdisplay = 1920; mode.vdisplay = 1080;
    struct drm_mode_create_blob cb;
    memset(&cb, 0, sizeof cb);
    cb.data = (uintptr_t)&mode; cb.length = sizeof mode;
    errno = 0;
    CHECK(ioctl(fd, IOCTL_CREATEBLOB, &cb) == 0 && cb.blob_id, "CREATEBLOB errno %d", errno);
    if (cb.blob_id) {
        struct drm_mode_get_blob gb;
        memset(&gb, 0, sizeof gb);
        gb.blob_id = cb.blob_id;
        errno = 0;
        // length 0 asks for the size, exactly like the kernel documents
        CHECK(ioctl(fd, IOCTL_GETPROPBLOB, &gb) == 0 && gb.length == sizeof mode,
              "GETPROPBLOB length len=%u errno %d", gb.length, errno);
        struct drm_mode_modeinfo back;
        memset(&back, 0, sizeof back);
        gb.data = (uintptr_t)&back;             // gb.length is the real length now
        CHECK(ioctl(fd, IOCTL_GETPROPBLOB, &gb) == 0, "GETPROPBLOB data errno %d", errno);
        CHECK(!memcmp(&mode, &back, sizeof mode), "mode blob did not round-trip");
        gb.data = 0;
        errno = 0;
        CHECK(ioctl(fd, IOCTL_GETPROPBLOB, &gb) == -1 && errno == EFAULT,
              "NULL blob buffer errno %d", errno);
    }
    struct drm_mode_get_blob bad;
    memset(&bad, 0, sizeof bad);
    bad.blob_id = 0xdeadbeefu;
    errno = 0;
    CHECK(ioctl(fd, IOCTL_GETPROPBLOB, &bad) == -1 && errno == ENOENT,
          "unknown blob id errno %d", errno);

    struct drm_mode_get_property bogus;
    memset(&bogus, 0, sizeof bogus);
    bogus.prop_id = 0xdeadbeefu;
    errno = 0;
    CHECK(ioctl(fd, IOCTL_GETPROPERTY, &bogus) == -1 && errno == ENOENT,
          "unknown property id errno %d", errno);

    if (modes) munmap(modes, 128 * sizeof *modes);
    if (props) munmap(props, 128 * 4);
    if (pvals) munmap(pvals, 128 * 8);
    if (encl) munmap(encl, 128 * 4);
    munmap(page, 8 * 4096);
    close(fd);
    printf("[dri-app] t12 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 13 waits on relative and absolute vblanks, takes a vblank event, then
// commits an overlay plane at 256x256 and turns it off before the crtc.
static uint64_t prop_value(int fd, uint32_t obj, uint32_t type, const char *name, int *found)
{
    uint32_t ids[128];
    uint64_t vals[128];
    struct drm_mode_obj_get_properties gp;
    memset(&gp, 0, sizeof gp);
    gp.obj_id = obj;
    gp.obj_type = type;
    if (found) *found = 0;
    if (ioctl(fd, IOCTL_OBJ_GETPROPS, &gp) || !gp.count_props)
        return 0;
    uint32_t n = gp.count_props > 128 ? 128 : gp.count_props;
    gp.props_ptr = (uintptr_t)ids;
    gp.prop_values_ptr = (uintptr_t)vals;
    gp.count_props = n;
    if (ioctl(fd, IOCTL_OBJ_GETPROPS, &gp))
        return 0;
    for (uint32_t i = 0; i < n; i++) {
        struct drm_mode_get_property pr;
        memset(&pr, 0, sizeof pr);
        pr.prop_id = ids[i];
        if (ioctl(fd, IOCTL_GETPROPERTY, &pr))
            continue;
        if (!strcmp(pr.name, name)) {
            if (found) *found = 1;
            return vals[i];
        }
    }
    return 0;
}

static int wait_vblank(int fd, uint32_t type, uint32_t seq, uint64_t sig, uint32_t *out)
{
    union drm_wait_vblank wv;
    memset(&wv, 0, sizeof wv);
    wv.request.type = type;
    wv.request.sequence = seq;
    wv.request.signal = sig;
    if (ioctl(fd, IOCTL_WAIT_VBLANK, &wv))
        return -errno;
    if (out) *out = wv.reply.sequence;
    return 0;
}

// a commit that touches only one plane: FB_ID/CRTC_ID and, when on, the
// source/destination rectangles. fb == 0 turns the plane off.
static int plane_commit(int fd, uint32_t plane, uint32_t crtc, uint32_t fb,
                        uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t flags)
{
    uint32_t pid[12], cnt[1], obj[1] = { plane };
    uint64_t pv[12];
    int n = 0;
    #define PP(nm, val) do { \
        uint32_t _t = find_prop(fd, plane, 0xeeeeeeeeu, nm); \
        if (!_t) return -100 - n; \
        pid[n] = _t; pv[n] = (val); n++; \
    } while (0)
    PP("FB_ID", fb);
    PP("CRTC_ID", fb ? crtc : 0);
    if (fb) {
        PP("SRC_X", 0); PP("SRC_Y", 0);
        PP("SRC_W", (uint64_t)w << 16); PP("SRC_H", (uint64_t)h << 16);
        PP("CRTC_X", x); PP("CRTC_Y", y);
        PP("CRTC_W", w); PP("CRTC_H", h);
    }
    #undef PP
    cnt[0] = (uint32_t)n;
    struct drm_mode_atomic at;
    memset(&at, 0, sizeof at);
    at.flags = flags;
    at.count_objs = 1;
    at.objs_ptr = (uintptr_t)obj;
    at.count_props_ptr = (uintptr_t)cnt;
    at.props_ptr = (uintptr_t)pid;
    at.prop_values_ptr = (uintptr_t)pv;
    return ioctl(fd, IOCTL_ATOMIC, &at) ? -errno : 0;
}

static void test13(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open errno %d", errno);
    if (fd < 0) { printf("[dri-app] t13 FAIL fail=1\n"); return; }

    struct free_output o;
    int prc = pick_free_output(fd, "t13", &o);
    if (prc == -1) {
        close(fd);
        printf("[dri-app] t13 PASS fail=0 (skipped)\n");
        return;
    }
    if (prc < 0) { close(fd); printf("[dri-app] t13 FAIL fail=%d\n", g_fail - g0); return; }
    uint32_t crtc = o.crtc, conn = o.conn, plane = o.plane, w = o.w, h = o.h;

    struct drm_mode_create_dumb cd;
    struct drm_mode_fb_cmd2 fb;
    struct drm_mode_create_blob cb;
    uint32_t *px = MAP_FAILED;
    if (make_fb_and_mode(fd, &o, &cd, &fb, &cb, &px) < 0) {
        close(fd);
        printf("[dri-app] t13 FAIL fail=%d\n", g_fail - g0);
        return;
    }
    int r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0400, 0, NO_IN_FENCE);
    printf("[dri-app] t13 modeset -> %d\n", r);
    CHECK(r == 0, "modeset for vblank %d", r);

    if (!r) {
        // the high-crtc bits are how the legacy ioctl names a crtc other than
        // the first one; the value is the GETRESOURCES index.
        uint32_t hi = DRM_VBLANK_HIGH_CRTC(o.crtc_idx);
        uint32_t seq = 0;
        int vr = wait_vblank(fd, DRM_VBLANK_RELATIVE | hi, 1, 0, &seq);
        printf("[dri-app] t13 wait relative 1 (crtc idx %u) -> %d seq=%u\n", o.crtc_idx, vr, seq);
        CHECK(vr == 0 && seq > 0, "relative vblank wait %d seq=%u", vr, seq);

        uint32_t target = seq + 2, seq2 = 0;
        vr = wait_vblank(fd, DRM_VBLANK_ABSOLUTE | hi, target, 0, &seq2);
        printf("[dri-app] t13 wait absolute %u -> %d seq=%u\n", target, vr, seq2);
        CHECK(vr == 0 && seq2 >= target, "absolute vblank wait %d seq=%u target=%u", vr, seq2, target);

        // the async form: queue one event, then read it off the fd
        vr = wait_vblank(fd, DRM_VBLANK_EVENT | DRM_VBLANK_RELATIVE | hi, 1, 0x56565656ull, NULL);
        CHECK(vr == 0, "vblank event request %d", vr);
        struct pollfd pfd = { fd, POLLIN, 0 };
        int p = poll(&pfd, 1, 3000);
        struct drm_event_vblank ev;
        memset(&ev, 0, sizeof ev);
        long rr = p > 0 ? read(fd, &ev, sizeof ev) : -1;
        printf("[dri-app] t13 vblank event poll=%d read=%ld type=%u user_data=0x%llx seq=%u\n",
               p, rr, ev.type, (unsigned long long)ev.user_data, ev.sequence);
        CHECK(rr == (long)sizeof ev, "no vblank event (read %ld)", rr);
        CHECK(ev.type == DRM_EVENT_VBLANK && ev.user_data == 0x56565656ull, "vblank event payload");
    }

    // an overlay plane on this crtc that can scan out XRGB8888
    struct drm_mode_get_plane_res pr;
    memset(&pr, 0, sizeof pr);
    uint32_t planes[128] = { 0 };
    pr.plane_id_ptr = (uintptr_t)planes;
    CHECK(ioctl(fd, IOCTL_PLANE_RES, &pr) == 0, "PLANE_RES errno %d", errno);
    if (pr.count_planes > 128) pr.count_planes = 128;
    CHECK(ioctl(fd, IOCTL_PLANE_RES, &pr) == 0, "PLANE_RES fill errno %d", errno);
    uint32_t ov = 0;
    for (uint32_t i = 0; i < pr.count_planes && !ov; i++) {
        if (planes[i] == plane)
            continue;
        struct drm_mode_get_plane gp;
        memset(&gp, 0, sizeof gp);
        gp.plane_id = planes[i];
        if (ioctl(fd, IOCTL_GETPLANE, &gp))
            continue;
        if (!(gp.possible_crtcs & (1u << (o.crtc_idx & 31))))
            continue;
        // DRM_PLANE_TYPE_OVERLAY = 0; a cursor plane needs CUR_W/CUR_H, not this.
        int found = 0;
        uint64_t t = prop_value(fd, planes[i], 0xeeeeeeeeu, "type", &found);
        if (found && t == 0)
            ov = planes[i];
    }
    printf("[dri-app] t13 %u planes, overlay=%u\n", pr.count_planes, ov);
    if (!ov) {
        printf("[dri-app] t13 no overlay plane for crtc %u, skip the plane half\n", crtc);
    } else {
        struct drm_mode_create_dumb c2;
        memset(&c2, 0, sizeof c2);
        c2.width = 256; c2.height = 256; c2.bpp = 32;
        CHECK(ioctl(fd, IOCTL_CREATE_DUMB, &c2) == 0, "overlay CREATE_DUMB errno %d", errno);
        struct drm_mode_fb_cmd2 f2;
        memset(&f2, 0, sizeof f2);
        f2.width = c2.width; f2.height = c2.height;
        f2.pixel_format = 0x34325258u;   // XRGB8888
        f2.handles[0] = c2.handle; f2.pitches[0] = c2.pitch;
        CHECK(ioctl(fd, IOCTL_ADDFB2, &f2) == 0, "overlay ADDFB2 errno %d", errno);

        int pr2 = plane_commit(fd, ov, crtc, f2.fb_id, 0, 0, 256, 256, 0x0100);
        printf("[dri-app] t13 overlay TEST_ONLY -> %d\n", pr2);
        CHECK(pr2 == 0, "overlay TEST_ONLY %d", pr2);
        pr2 = plane_commit(fd, ov, crtc, f2.fb_id, 0, 0, 256, 256, 0);
        printf("[dri-app] t13 overlay commit -> %d\n", pr2);
        CHECK(pr2 == 0, "overlay commit %d", pr2);
        if (!pr2) {
            uint64_t bf = prop_value(fd, ov, 0xeeeeeeeeu, "FB_ID", NULL);
            uint64_t bc = prop_value(fd, ov, 0xeeeeeeeeu, "CRTC_ID", NULL);
            printf("[dri-app] t13 overlay readback fb=%llu crtc=%llu (want %u/%u)\n",
                   (unsigned long long)bf, (unsigned long long)bc, f2.fb_id, crtc);
            CHECK(bf == f2.fb_id && bc == crtc, "overlay state did not stick");
        }
        pr2 = plane_commit(fd, ov, crtc, 0, 0, 0, 0, 0, 0);
        printf("[dri-app] t13 overlay off -> %d\n", pr2);
        CHECK(pr2 == 0, "overlay disable %d", pr2);
        if (!pr2)
            CHECK(prop_value(fd, ov, 0xeeeeeeeeu, "FB_ID", NULL) == 0, "overlay still has an fb");
        unsigned int f2id = f2.fb_id;
        CHECK(ioctl(fd, IOCTL_RMFB, &f2id) == 0, "overlay RMFB errno %d", errno);
        struct drm_mode_destroy_dumb d2 = { c2.handle };
        CHECK(ioctl(fd, IOCTL_DESTROY_DUMB, &d2) == 0, "overlay DESTROY_DUMB errno %d", errno);
    }

    r = atomic_set(fd, crtc, conn, plane, 0, 0, w, h, 0x0400, 0, NO_IN_FENCE);
    printf("[dri-app] t13 atomic disable -> %d\n", r);
    CHECK(r == 0, "atomic disable %d", r);

    unsigned int fbid = fb.fb_id;
    CHECK(ioctl(fd, IOCTL_RMFB, &fbid) == 0, "RMFB errno %d", errno);
    if (px != MAP_FAILED) munmap(px, cd.size);
    struct drm_mode_destroy_dumb d = { cd.handle };
    CHECK(ioctl(fd, IOCTL_DESTROY_DUMB, &d) == 0, "DESTROY_DUMB errno %d", errno);
    close(fd);
    printf("[dri-app] t13 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 14 puts a 64x64 dumb buffer on a cursor plane at an offset, checks readback
// and turns it off. i915 supports 64, 128 and 256 wide cursors.
static void test14(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open errno %d", errno);
    if (fd < 0) { printf("[dri-app] t14 FAIL fail=1\n"); return; }

    struct free_output o;
    int prc = pick_free_output(fd, "t14", &o);
    if (prc == -1) {
        close(fd);
        printf("[dri-app] t14 PASS fail=0 (skipped)\n");
        return;
    }
    if (prc < 0) { close(fd); printf("[dri-app] t14 FAIL fail=%d\n", g_fail - g0); return; }
    uint32_t crtc = o.crtc, conn = o.conn, plane = o.plane, w = o.w, h = o.h;

    struct drm_mode_create_dumb cd;
    struct drm_mode_fb_cmd2 fb;
    struct drm_mode_create_blob cb;
    uint32_t *px = MAP_FAILED;
    if (make_fb_and_mode(fd, &o, &cd, &fb, &cb, &px) < 0) {
        close(fd);
        printf("[dri-app] t14 FAIL fail=%d\n", g_fail - g0);
        return;
    }
    int r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0400, 0, NO_IN_FENCE);
    printf("[dri-app] t14 modeset -> %d\n", r);
    CHECK(r == 0, "modeset for the cursor %d", r);

    struct drm_mode_get_plane_res pr;
    memset(&pr, 0, sizeof pr);
    uint32_t planes[128] = { 0 };
    pr.plane_id_ptr = (uintptr_t)planes;
    CHECK(ioctl(fd, IOCTL_PLANE_RES, &pr) == 0, "PLANE_RES errno %d", errno);
    if (pr.count_planes > 128) pr.count_planes = 128;
    CHECK(ioctl(fd, IOCTL_PLANE_RES, &pr) == 0, "PLANE_RES fill errno %d", errno);
    uint32_t cur = 0;
    for (uint32_t i = 0; i < pr.count_planes && !cur; i++) {
        if (planes[i] == plane)
            continue;
        struct drm_mode_get_plane gp;
        memset(&gp, 0, sizeof gp);
        gp.plane_id = planes[i];
        if (ioctl(fd, IOCTL_GETPLANE, &gp))
            continue;
        if (!(gp.possible_crtcs & (1u << (o.crtc_idx & 31))))
            continue;
        int found = 0;
        uint64_t t = prop_value(fd, planes[i], 0xeeeeeeeeu, "type", &found);
        if (found && t == 2)
            cur = planes[i];
    }
    printf("[dri-app] t14 %u planes, cursor=%u\n", pr.count_planes, cur);
    if (r) {
        printf("[dri-app] t14 modeset failed, skip the cursor half\n");
    } else if (!cur) {
        printf("[dri-app] t14 no cursor plane for crtc %u, skip\n", crtc);
    } else {
        struct drm_mode_create_dumb c2;
        memset(&c2, 0, sizeof c2);
        c2.width = 64; c2.height = 64; c2.bpp = 32;
        CHECK(ioctl(fd, IOCTL_CREATE_DUMB, &c2) == 0, "cursor CREATE_DUMB errno %d", errno);
        struct drm_mode_fb_cmd2 f2;
        memset(&f2, 0, sizeof f2);
        f2.width = c2.width; f2.height = c2.height;
        // i915's cursor plane advertises ARGB8888 only (intel_cursor_formats);
        // XRGB8888 is rejected by the core's format check.
        f2.pixel_format = 0x34325241u;   // ARGB8888
        f2.handles[0] = c2.handle; f2.pitches[0] = c2.pitch;
        CHECK(ioctl(fd, IOCTL_ADDFB2, &f2) == 0, "cursor ADDFB2 errno %d", errno);

        int pr2 = plane_commit(fd, cur, crtc, f2.fb_id, 32, 32, 64, 64, 0x0100);
        printf("[dri-app] t14 cursor TEST_ONLY -> %d\n", pr2);
        CHECK(pr2 == 0, "cursor TEST_ONLY %d", pr2);
        pr2 = plane_commit(fd, cur, crtc, f2.fb_id, 32, 32, 64, 64, 0);
        printf("[dri-app] t14 cursor commit -> %d\n", pr2);
        CHECK(pr2 == 0, "cursor commit %d", pr2);
        if (!pr2) {
            uint64_t bf = prop_value(fd, cur, 0xeeeeeeeeu, "FB_ID", NULL);
            uint64_t bc = prop_value(fd, cur, 0xeeeeeeeeu, "CRTC_ID", NULL);
            printf("[dri-app] t14 cursor readback fb=%llu crtc=%llu (want %u/%u)\n",
                   (unsigned long long)bf, (unsigned long long)bc, f2.fb_id, crtc);
            CHECK(bf == f2.fb_id && bc == crtc, "cursor state did not stick");
        }
        pr2 = plane_commit(fd, cur, crtc, 0, 0, 0, 0, 0, 0);
        printf("[dri-app] t14 cursor off -> %d\n", pr2);
        CHECK(pr2 == 0, "cursor disable %d", pr2);
        if (!pr2)
            CHECK(prop_value(fd, cur, 0xeeeeeeeeu, "FB_ID", NULL) == 0, "cursor still has an fb");
        unsigned int f2id = f2.fb_id;
        CHECK(ioctl(fd, IOCTL_RMFB, &f2id) == 0, "cursor RMFB errno %d", errno);
        struct drm_mode_destroy_dumb d2 = { c2.handle };
        CHECK(ioctl(fd, IOCTL_DESTROY_DUMB, &d2) == 0, "cursor DESTROY_DUMB errno %d", errno);
    }

    r = atomic_set(fd, crtc, conn, plane, 0, 0, w, h, 0x0400, 0, NO_IN_FENCE);
    printf("[dri-app] t14 atomic disable -> %d\n", r);
    CHECK(r == 0, "atomic disable %d", r);

    unsigned int fbid = fb.fb_id;
    CHECK(ioctl(fd, IOCTL_RMFB, &fbid) == 0, "RMFB errno %d", errno);
    if (px != MAP_FAILED) munmap(px, cd.size);
    struct drm_mode_destroy_dumb d = { cd.handle };
    CHECK(ioctl(fd, IOCTL_DESTROY_DUMB, &d) == 0, "DESTROY_DUMB errno %d", errno);
    close(fd);
    printf("[dri-app] t14 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 15 commits primary and overlay together with a page-flip event, then flips
// again with a new primary buffer and a moved overlay.
static int commit_two_planes(int fd, uint32_t crtc, uint32_t conn,
                             uint32_t p1, uint32_t fb1, uint32_t p2, uint32_t fb2,
                             uint32_t w, uint32_t h, uint32_t flags, uint64_t ud)
{
    uint32_t objs[4] = { crtc, conn, p1, p2 }, cnt[4] = { 0, 0, 0, 0 };
    uint32_t pid[48];
    uint64_t pv[48];
    int n = 0;
    #define A(obj, type, nm, val) do { \
        uint32_t _t = find_prop(fd, obj, type, nm); \
        if (!_t) return -100 - n; \
        pid[n] = _t; pv[n] = (val); n++; } while (0)
    // no MODE_ID/ACTIVE: the crtc is already on and this is a plane-only flip.
    A(conn, 0xc0c0c0c0u, "CRTC_ID", crtc);
    cnt[1] = 1;
    A(p1, 0xeeeeeeeeu, "FB_ID", fb1); A(p1, 0xeeeeeeeeu, "CRTC_ID", crtc);
    A(p1, 0xeeeeeeeeu, "SRC_X", 0); A(p1, 0xeeeeeeeeu, "SRC_Y", 0);
    A(p1, 0xeeeeeeeeu, "SRC_W", (uint64_t)w << 16); A(p1, 0xeeeeeeeeu, "SRC_H", (uint64_t)h << 16);
    A(p1, 0xeeeeeeeeu, "CRTC_X", 0); A(p1, 0xeeeeeeeeu, "CRTC_Y", 0);
    A(p1, 0xeeeeeeeeu, "CRTC_W", w); A(p1, 0xeeeeeeeeu, "CRTC_H", h);
    cnt[2] = (uint32_t)n - cnt[1];
    A(p2, 0xeeeeeeeeu, "FB_ID", fb2); A(p2, 0xeeeeeeeeu, "CRTC_ID", crtc);
    A(p2, 0xeeeeeeeeu, "SRC_X", 0); A(p2, 0xeeeeeeeeu, "SRC_Y", 0);
    A(p2, 0xeeeeeeeeu, "SRC_W", (uint64_t)256 << 16); A(p2, 0xeeeeeeeeu, "SRC_H", (uint64_t)256 << 16);
    A(p2, 0xeeeeeeeeu, "CRTC_X", 100); A(p2, 0xeeeeeeeeu, "CRTC_Y", 100);
    A(p2, 0xeeeeeeeeu, "CRTC_W", 256); A(p2, 0xeeeeeeeeu, "CRTC_H", 256);
    cnt[3] = (uint32_t)n - cnt[1] - cnt[2];
    #undef A
    struct drm_mode_atomic at;
    memset(&at, 0, sizeof at);
    at.flags = flags;
    at.count_objs = 4;
    at.objs_ptr = (uintptr_t)objs;
    at.count_props_ptr = (uintptr_t)cnt;
    at.props_ptr = (uintptr_t)pid;
    at.prop_values_ptr = (uintptr_t)pv;
    at.user_data = ud;
    return ioctl(fd, IOCTL_ATOMIC, &at) ? -errno : 0;
}

static void test15(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open errno %d", errno);
    if (fd < 0) { printf("[dri-app] t15 FAIL fail=1\n"); return; }

    struct free_output o;
    int prc = pick_free_output(fd, "t15", &o);
    if (prc == -1) {
        close(fd);
        printf("[dri-app] t15 PASS fail=0 (skipped)\n");
        return;
    }
    if (prc < 0) { close(fd); printf("[dri-app] t15 FAIL fail=%d\n", g_fail - g0); return; }
    uint32_t crtc = o.crtc, conn = o.conn, plane = o.plane, w = o.w, h = o.h;

    struct drm_mode_create_dumb cd, cd2;
    struct drm_mode_fb_cmd2 fb, fb2;
    struct drm_mode_create_blob cb, cb2;
    uint32_t *px = MAP_FAILED, *px2 = MAP_FAILED;
    if (make_fb_and_mode(fd, &o, &cd, &fb, &cb, &px) < 0 ||
        make_fb_and_mode(fd, &o, &cd2, &fb2, &cb2, &px2) < 0) {
        close(fd);
        printf("[dri-app] t15 FAIL fail=%d\n", g_fail - g0);
        return;
    }
    int r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0400, 0, NO_IN_FENCE);
    printf("[dri-app] t15 modeset -> %d\n", r);
    CHECK(r == 0, "modeset %d", r);
    if (r) {
        close(fd);
        printf("[dri-app] t15 FAIL fail=%d\n", g_fail - g0);
        return;
    }

    // an overlay plane for this crtc (type 0) and a 256x256 fb for it
    struct drm_mode_get_plane_res pr;
    memset(&pr, 0, sizeof pr);
    uint32_t planes[128] = { 0 };
    pr.plane_id_ptr = (uintptr_t)planes;
    CHECK(ioctl(fd, IOCTL_PLANE_RES, &pr) == 0, "PLANE_RES errno %d", errno);
    if (pr.count_planes > 128) pr.count_planes = 128;
    CHECK(ioctl(fd, IOCTL_PLANE_RES, &pr) == 0, "PLANE_RES fill errno %d", errno);
    uint32_t ov = 0;
    for (uint32_t i = 0; i < pr.count_planes && !ov; i++) {
        if (planes[i] == plane)
            continue;
        struct drm_mode_get_plane gp;
        memset(&gp, 0, sizeof gp);
        gp.plane_id = planes[i];
        if (ioctl(fd, IOCTL_GETPLANE, &gp))
            continue;
        if (!(gp.possible_crtcs & (1u << (o.crtc_idx & 31))))
            continue;
        int found = 0;
        uint64_t t = prop_value(fd, planes[i], 0xeeeeeeeeu, "type", &found);
        if (found && t == 0)
            ov = planes[i];
    }
    if (!ov) {
        printf("[dri-app] t15 no overlay plane, skip the combined commit\n");
    } else {
        struct drm_mode_create_dumb co;
        memset(&co, 0, sizeof co);
        co.width = 256; co.height = 256; co.bpp = 32;
        CHECK(ioctl(fd, IOCTL_CREATE_DUMB, &co) == 0, "overlay CREATE_DUMB errno %d", errno);
        struct drm_mode_fb_cmd2 fo;
        memset(&fo, 0, sizeof fo);
        fo.width = 256; fo.height = 256; fo.pixel_format = 0x34325258u;
        fo.handles[0] = co.handle; fo.pitches[0] = co.pitch;
        CHECK(ioctl(fd, IOCTL_ADDFB2, &fo) == 0, "overlay ADDFB2 errno %d", errno);

        // frame 1: both planes, one commit, a flip event
        int cr = commit_two_planes(fd, crtc, conn, plane, fb.fb_id, ov, fo.fb_id,
                                   w, h, 0x1 /* PAGE_FLIP_EVENT */, 0x15151515ull);
        printf("[dri-app] t15 two-plane commit -> %d\n", cr);
        CHECK(cr == 0, "two-plane commit %d", cr);
        struct pollfd pfd = { fd, POLLIN, 0 };
        int p = poll(&pfd, 1, 3000);
        struct drm_event_vblank ev;
        memset(&ev, 0, sizeof ev);
        long rr = p > 0 ? read(fd, &ev, sizeof ev) : -1;
        printf("[dri-app] t15 flip event poll=%d read=%ld type=%u user_data=0x%llx\n",
               p, rr, ev.type, (unsigned long long)ev.user_data);
        CHECK(rr == (long)sizeof ev, "no flip event (read %ld)", rr);
        CHECK(ev.type == 2 && ev.user_data == 0x15151515ull, "flip event payload");

        // frame 2: the next primary fb (a real flip) and the overlay moved
        cr = commit_two_planes(fd, crtc, conn, plane, fb2.fb_id, ov, fo.fb_id,
                               w, h, 0x1, 0x25252525ull);
        printf("[dri-app] t15 second flip -> %d\n", cr);
        CHECK(cr == 0, "second flip %d", cr);
        p = poll(&pfd, 1, 3000);
        memset(&ev, 0, sizeof ev);
        rr = p > 0 ? read(fd, &ev, sizeof ev) : -1;
        printf("[dri-app] t15 second event read=%ld user_data=0x%llx\n",
               rr, (unsigned long long)ev.user_data);
        CHECK(rr == (long)sizeof ev && ev.user_data == 0x25252525ull, "second flip event");
        struct drm_mode_crtc crc;
        memset(&crc, 0, sizeof crc);
        crc.crtc_id = crtc;
        if (!ioctl(fd, IOCTL_GETCRTC, &crc))
            CHECK(crc.fb_id == fb2.fb_id, "crtc fb %u, want %u", crc.fb_id, fb2.fb_id);
        CHECK(prop_value(fd, ov, 0xeeeeeeeeu, "FB_ID", NULL) == fo.fb_id,
              "overlay fb lost in the flip");

        int pr2 = plane_commit(fd, ov, crtc, 0, 0, 0, 0, 0, 0);
        CHECK(pr2 == 0, "overlay disable %d", pr2);
        unsigned int foid = fo.fb_id;
        CHECK(ioctl(fd, IOCTL_RMFB, &foid) == 0, "overlay RMFB errno %d", errno);
        struct drm_mode_destroy_dumb dco = { co.handle };
        CHECK(ioctl(fd, IOCTL_DESTROY_DUMB, &dco) == 0, "overlay DESTROY_DUMB errno %d", errno);
    }

    r = atomic_set(fd, crtc, conn, plane, 0, 0, w, h, 0x0400, 0, NO_IN_FENCE);
    printf("[dri-app] t15 atomic disable -> %d\n", r);
    CHECK(r == 0, "atomic disable %d", r);

    unsigned int f1 = fb.fb_id, f2 = fb2.fb_id;
    CHECK(ioctl(fd, IOCTL_RMFB, &f1) == 0, "RMFB 1 errno %d", errno);
    CHECK(ioctl(fd, IOCTL_RMFB, &f2) == 0, "RMFB 2 errno %d", errno);
    if (px != MAP_FAILED) munmap(px, cd.size);
    if (px2 != MAP_FAILED) munmap(px2, cd2.size);
    struct drm_mode_destroy_dumb d1 = { cd.handle };
    struct drm_mode_destroy_dumb d2 = { cd2.handle };
    CHECK(ioctl(fd, IOCTL_DESTROY_DUMB, &d1) == 0, "DESTROY_DUMB 1 errno %d", errno);
    CHECK(ioctl(fd, IOCTL_DESTROY_DUMB, &d2) == 0, "DESTROY_DUMB 2 errno %d", errno);
    close(fd);
    printf("[dri-app] t15 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 16 programs a real degamma and gamma LUT and a CTM, then checks the
// readback ids. bad blobs get -EINVAL, and a LUT commit runs the DSB path.
static int color_commit(int fd, uint32_t crtc, uint32_t gamma, uint32_t degamma,
                        uint32_t ctm, uint32_t flags)
{
    uint32_t obj[1] = { crtc }, cnt[1] = { 0 };
    uint32_t pid[3];
    uint64_t pv[3];
    int n = 0;
    #define CP(nm, val) do { \
        uint32_t _t = find_prop(fd, crtc, 0xccccccccu, nm); \
        if (!_t) return -101 - n; \
        pid[n] = _t; pv[n] = (val); n++; } while (0)
    if (gamma != 0xffffffffu) CP("GAMMA_LUT", gamma);
    if (degamma != 0xffffffffu) CP("DEGAMMA_LUT", degamma);
    if (ctm != 0xffffffffu) CP("CTM", ctm);
    #undef CP
    cnt[0] = (uint32_t)n;
    struct drm_mode_atomic at;
    memset(&at, 0, sizeof at);
    at.flags = flags;
    at.count_objs = 1;
    at.objs_ptr = (uintptr_t)obj;
    at.count_props_ptr = (uintptr_t)cnt;
    at.props_ptr = (uintptr_t)pid;
    at.prop_values_ptr = (uintptr_t)pv;
    return ioctl(fd, IOCTL_ATOMIC, &at) ? -errno : 0;
}

static uint32_t make_lut_blob(int fd, int n, int mode, uint32_t *out_id)
{
    struct drm_color_lut { uint16_t r, g, b, rsvd; };
    size_t bytes = sizeof(struct drm_color_lut) * (size_t)n;
    struct drm_color_lut *lut = fresh(bytes);
    if (!lut)
        return 0;
    for (int i = 0; i < n; i++) {
        uint16_t v = (uint16_t)(((unsigned)i * 65535u) / (unsigned)(n > 1 ? n - 1 : 1));
        if (mode == 1) v = (uint16_t)(65535u - v);         // decreasing: rejected
        lut[i].r = v; lut[i].g = v; lut[i].b = v; lut[i].rsvd = 0;
        if (mode == 2) lut[i].g = (uint16_t)(v / 2);       // channels differ: rejected
    }
    struct drm_mode_create_blob cb;
    memset(&cb, 0, sizeof cb);
    cb.data = (uintptr_t)lut;
    cb.length = (uint32_t)bytes;
    int r = ioctl(fd, IOCTL_CREATEBLOB, &cb);
    munmap(lut, bytes);
    if (r)
        return 0;
    *out_id = cb.blob_id;
    return cb.blob_id;
}

static uint32_t make_ctm_blob(int fd, uint64_t ncoeff, uint32_t *out_id)
{
    // drm_color_ctm is a 9-entry S31.32 sign-magnitude matrix; an identity here.
    size_t bytes = sizeof(uint64_t) * (size_t)ncoeff;
    uint64_t *m = fresh(bytes);
    if (!m)
        return 0;
    for (size_t i = 0; i < ncoeff; i++)
        m[i] = (i % 4 == 0 && i < 9) ? (1ull << 32) : 0;   // diagonal 1.0
    struct drm_mode_create_blob cb;
    memset(&cb, 0, sizeof cb);
    cb.data = (uintptr_t)m;
    cb.length = (uint32_t)bytes;
    int r = ioctl(fd, IOCTL_CREATEBLOB, &cb);
    munmap(m, bytes);
    if (r)
        return 0;
    *out_id = cb.blob_id;
    return cb.blob_id;
}

static void test16(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open errno %d", errno);
    if (fd < 0) { printf("[dri-app] t16 FAIL fail=1\n"); return; }

    struct free_output o;
    int prc = pick_free_output(fd, "t16", &o);
    if (prc == -1) {
        close(fd);
        printf("[dri-app] t16 PASS fail=0 (skipped)\n");
        return;
    }
    if (prc < 0) { close(fd); printf("[dri-app] t16 FAIL fail=%d\n", g_fail - g0); return; }
    uint32_t crtc = o.crtc, conn = o.conn, plane = o.plane, w = o.w, h = o.h;

    // the color surface a compositor enumerates on the crtc. the LUT SIZE props
    // are IMMUTABLE range props whose *current value* is the size (the range
    // min/max are 0..UINT_MAX, so read the attached value, not the range).
    int fg = 0, fd_ = 0, fc = 0, fsg = 0, fsd = 0;
    uint64_t gsize = prop_value(fd, crtc, 0xccccccccu, "GAMMA_LUT_SIZE", &fsg);
    uint64_t dsize = prop_value(fd, crtc, 0xccccccccu, "DEGAMMA_LUT_SIZE", &fsd);
    uint64_t vg = prop_value(fd, crtc, 0xccccccccu, "GAMMA_LUT", &fg);
    uint64_t vdg = prop_value(fd, crtc, 0xccccccccu, "DEGAMMA_LUT", &fd_);
    uint64_t vctm = prop_value(fd, crtc, 0xccccccccu, "CTM", &fc);
    printf("[dri-app] t16 props gamma=%d degamma=%d ctm=%d; gamma size=%llu degamma size=%llu\n",
           fg, fd_, fc, (unsigned long long)gsize, (unsigned long long)dsize);
    CHECK(fg && fd_ && fc, "crtc color props missing (g=%d dg=%d ctm=%d)", fg, fd_, fc);
    CHECK(fsg && gsize == 1024, "GAMMA_LUT_SIZE not 1024 (found=%d size=%llu)",
          fsg, (unsigned long long)gsize);
    CHECK(fsd && dsize == 129, "DEGAMMA_LUT_SIZE not 129 (found=%d size=%llu)",
          fsd, (unsigned long long)dsize);
    // the boot state is "linear/pass-through": both LUT blobs and the CTM unset
    CHECK(vg == 0, "gamma set at boot (%llu)", (unsigned long long)vg);
    CHECK(vdg == 0, "degamma set at boot (%llu)", (unsigned long long)vdg);
    CHECK(vctm == 0, "ctm set at boot (%llu)", (unsigned long long)vctm);

    struct drm_mode_create_dumb cd;
    struct drm_mode_fb_cmd2 fb;
    struct drm_mode_create_blob cb;
    uint32_t *px = MAP_FAILED;
    if (make_fb_and_mode(fd, &o, &cd, &fb, &cb, &px) < 0) {
        close(fd);
        printf("[dri-app] t16 FAIL fail=%d\n", g_fail - g0);
        return;
    }
    int r = atomic_set(fd, crtc, conn, plane, fb.fb_id, cb.blob_id, w, h, 0x0400, 0, NO_IN_FENCE);
    printf("[dri-app] t16 modeset -> %d\n", r);
    CHECK(r == 0, "modeset %d", r);

    if (!r) {
        // negative cases first (nothing is committed): each is the driver's
        // own -EINVAL, and none of them should change the live state.
        uint32_t id = 0;
        uint32_t small = make_lut_blob(fd, 64, 0, &id);        // wrong length
        CHECK(small != 0, "small LUT CREATEBLOB");
        int nr = small ? color_commit(fd, crtc, small, 0xffffffffu, 0xffffffffu, 0x0100) : 0;
        printf("[dri-app] t16 gamma LUT 64 entries -> %d\n", nr);
        CHECK(small && nr == -EINVAL, "wrong-size gamma LUT %d (want EINVAL)", nr);

        // the degamma LUT is the one i915 validates (Xe_LPD+ sets
        // degamma_lut_tests = NON_DECREASING | EQUAL_CHANNELS, gamma_lut_tests
        // stays unset), so a decreasing / unequal-channel degamma is -EINVAL.
        uint32_t dec = make_lut_blob(fd, 129, 1, &id);         // decreasing
        CHECK(dec != 0, "decreasing degamma CREATEBLOB");
        nr = dec ? color_commit(fd, crtc, 0xffffffffu, dec, 0xffffffffu, 0x0100) : 0;
        printf("[dri-app] t16 degamma LUT decreasing -> %d\n", nr);
        CHECK(dec && nr == -EINVAL, "decreasing degamma LUT %d (want EINVAL)", nr);

        uint32_t uneq = make_lut_blob(fd, 129, 2, &id);        // channels differ
        CHECK(uneq != 0, "unequal-channel degamma CREATEBLOB");
        nr = uneq ? color_commit(fd, crtc, 0xffffffffu, uneq, 0xffffffffu, 0x0100) : 0;
        printf("[dri-app] t16 degamma LUT unequal channels -> %d\n", nr);
        CHECK(uneq && nr == -EINVAL, "unequal-channel degamma LUT %d (want EINVAL)", nr);

        uint32_t badctm = make_ctm_blob(fd, 8, &id);           // wrong size
        CHECK(badctm != 0, "8-coeff CTM CREATEBLOB");
        nr = badctm ? color_commit(fd, crtc, 0xffffffffu, 0xffffffffu, badctm, 0x0100) : 0;
        printf("[dri-app] t16 CTM 8 coefficients -> %d\n", nr);
        CHECK(badctm && nr == -EINVAL, "wrong-size CTM %d (want EINVAL)", nr);

        nr = color_commit(fd, crtc, 0xdeadbeefu, 0xffffffffu, 0xffffffffu, 0x0100);
        printf("[dri-app] t16 unknown blob id -> %d\n", nr);
        CHECK(nr == -EINVAL, "unknown LUT blob %d (want EINVAL)", nr);

        // the real thing: a monotonic 129-entry degamma LUT, a 1024-entry gamma
        // LUT and an identity CTM, committed together on a TEST_ONLY first, then
        // for real. A commit that actually carries a LUT is the only path that
        // makes i915 allocate and chain the DSB colour buffers.
        uint32_t dl = make_lut_blob(fd, 129, 0, &id);
        uint32_t gl = make_lut_blob(fd, 1024, 0, &id);
        uint32_t ct = make_ctm_blob(fd, 9, &id);
        CHECK(dl && gl && ct, "LUT/CTM CREATEBLOB dl=%u gl=%u ct=%u", dl, gl, ct);
        if (dl && gl && ct) {
            nr = color_commit(fd, crtc, gl, dl, ct, 0x0100);
            printf("[dri-app] t16 degamma+gamma+ctm TEST_ONLY -> %d\n", nr);
            CHECK(nr == 0, "color TEST_ONLY %d", nr);
            nr = color_commit(fd, crtc, gl, dl, ct, 0);
            printf("[dri-app] t16 degamma+gamma+ctm commit -> %d\n", nr);
            CHECK(nr == 0, "color commit %d", nr);
            if (!nr) {
                uint64_t bg = prop_value(fd, crtc, 0xccccccccu, "GAMMA_LUT", NULL);
                uint64_t bd = prop_value(fd, crtc, 0xccccccccu, "DEGAMMA_LUT", NULL);
                uint64_t bc = prop_value(fd, crtc, 0xccccccccu, "CTM", NULL);
                printf("[dri-app] t16 readback degamma=%llu gamma=%llu ctm=%llu (want %u/%u/%u)\n",
                       (unsigned long long)bd, (unsigned long long)bg,
                       (unsigned long long)bc, dl, gl, ct);
                CHECK(bd == dl, "degamma blob not live (%llu want %u)",
                      (unsigned long long)bd, dl);
                CHECK(bg == gl, "gamma blob not live (%llu want %u)",
                      (unsigned long long)bg, gl);
                CHECK(bc == ct, "ctm blob not live (%llu want %u)",
                      (unsigned long long)bc, ct);
                // the LUT blob itself reads back at its full byte length
                uint32_t blen = 0;
                uint16_t one[4] = { 0 };
                (void)read_blob(fd, gl, one, sizeof one, &blen);
                printf("[dri-app] t16 gamma blob len read=%u\n", blen);
                CHECK(blen == 1024 * 8, "gamma blob length %u (want %u)", blen, 1024 * 8);
            }
            // clear them again: a 0 blob is "linear/last boot state", accepted
            nr = color_commit(fd, crtc, 0, 0, 0, 0);
            printf("[dri-app] t16 clear luts+ctm -> %d\n", nr);
            CHECK(nr == 0, "color clear %d", nr);
            if (!nr) {
                CHECK(prop_value(fd, crtc, 0xccccccccu, "GAMMA_LUT", NULL) == 0,
                      "gamma not cleared");
                CHECK(prop_value(fd, crtc, 0xccccccccu, "DEGAMMA_LUT", NULL) == 0,
                      "degamma not cleared");
                CHECK(prop_value(fd, crtc, 0xccccccccu, "CTM", NULL) == 0,
                      "ctm not cleared");
            }
        }
    }

    r = atomic_set(fd, crtc, conn, plane, 0, 0, w, h, 0x0400, 0, NO_IN_FENCE);
    printf("[dri-app] t16 atomic disable -> %d\n", r);
    CHECK(r == 0, "atomic disable %d", r);
    unsigned int fbid = fb.fb_id;
    CHECK(ioctl(fd, IOCTL_RMFB, &fbid) == 0, "RMFB errno %d", errno);
    if (px != MAP_FAILED) munmap(px, cd.size);
    struct drm_mode_destroy_dumb d = { cd.handle };
    CHECK(ioctl(fd, IOCTL_DESTROY_DUMB, &d) == 0, "DESTROY_DUMB errno %d", errno);
    close(fd);
    printf("[dri-app] t16 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

// test 17: GETFB2, the fb -> gem-handle query
// A compositor that has an fb id (from ADDFB2, or a client's fb) asks the
// kernel for its geometry and the gem handles behind each plane. GETFB2 creates
// a NEW handle in the caller's file (drm_gem_handle_create -> drm_vma_node_allow
// + file_priv->object_idr), which is a path nothing else here reaches, and it is
// an unprivileged ioctl so a non-master question still answers geometry with
// zero handles. It needs no free output: it only queries the fb we create.
static void test17(void)
{
    int g0 = g_fail;
    int fd = open_card();
    CHECK(fd >= 0, "open card0 -> %d errno %d", fd, errno);
    if (fd < 0) { printf("[dri-app] t17 FAIL fail=1\n"); return; }

    struct drm_i915_gem_create cc;
    memset(&cc, 0, sizeof cc);
    cc.size = 16384;
    CHECK(ioctl(fd, IOCTL_I915_GEM_CREATE, &cc) == 0 && cc.handle,
          "GEM_CREATE errno %d", errno);
    if (!cc.handle) { close(fd); printf("[dri-app] t17 FAIL fail=%d\n", g_fail - g0); return; }

    struct drm_mode_fb_cmd2 fb;
    memset(&fb, 0, sizeof fb);
    fb.width = 64; fb.height = 48; fb.pixel_format = 0x34325258u;   // XRGB8888
    fb.handles[0] = cc.handle;
    fb.pitches[0] = 256;
    CHECK(ioctl(fd, IOCTL_ADDFB2, &fb) == 0 && fb.fb_id, "ADDFB2 errno %d", errno);
    printf("[dri-app] t17 fb=%u\n", fb.fb_id);
    if (fb.fb_id) {
        // the query: geometry comes back, the handles are new gem handles in
        // this file (the driver's create_handle, not the one we created with)
        struct drm_mode_fb_cmd2 q;
        memset(&q, 0, sizeof q);
        q.fb_id = fb.fb_id;
        errno = 0;
        int r = ioctl(fd, IOCTL_GETFB2, &q);
        printf("[dri-app] t17 GETFB2 r=%d w=%u h=%u fmt=0x%x flags=0x%x handle=%u pitch=%u\n",
               r, q.width, q.height, q.pixel_format, q.flags, q.handles[0], q.pitches[0]);
        CHECK(r == 0, "GETFB2 errno %d", errno);
        CHECK(q.width == 64 && q.height == 48, "GETFB2 geometry %ux%u", q.width, q.height);
        CHECK(q.pixel_format == 0x34325258u, "GETFB2 format 0x%x", q.pixel_format);
        CHECK(q.pitches[0] == 256, "GETFB2 pitch %u", q.pitches[0]);
        // the primary node is the master, so the handle is real and maps the
        // same memory the dumb object does
        CHECK(q.handles[0] != 0, "GETFB2 returned no handle to the master");
        if (q.handles[0]) {
            struct drm_i915_gem_mmap_offset mo;
            memset(&mo, 0, sizeof mo);
            mo.handle = q.handles[0]; mo.flags = 2;    // I915_MMAP_OFFSET_WB
            errno = 0;
            CHECK(ioctl(fd, IOCTL_I915_GEM_MMAP_OFFSET, &mo) == 0,
                  "mmap the GETFB2 handle errno %d", errno);
            if (mo.offset) {
                uint32_t *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mo.offset);
                CHECK(p != MAP_FAILED, "gem mmap errno %d", errno);
                if (p != MAP_FAILED) munmap(p, 4096);
            }
            // a handle the query made belongs to this file and closes by handle
            struct drm_gem_close qc = { q.handles[0], 0 };
            CHECK(ioctl(fd, IOCTL_GEM_CLOSE, &qc) == 0, "GEM_CLOSE on the query handle errno %d", errno);
        }
        // an unknown fb id is -ENOENT; the ioctl is unprivileged, so it must not
        // crash on a bad id
        memset(&q, 0, sizeof q);
        q.fb_id = fb.fb_id + 1000;
        errno = 0;
        CHECK(ioctl(fd, IOCTL_GETFB2, &q) == -1 && errno == ENOENT,
              "GETFB2 unknown fb errno %d", errno);
        // the legacy single-plane query: geometry only, and a handle to the master
        struct drm_mode_fb_cmd g;
        memset(&g, 0, sizeof g);
        g.fb_id = fb.fb_id;
        errno = 0;
        r = ioctl(fd, IOCTL_GETFB, &g);
        printf("[dri-app] t17 GETFB r=%d w=%u h=%u pitch=%u handle=%u\n",
               r, g.width, g.height, g.pitch, g.handle);
        CHECK(r == 0 && g.width == 64 && g.height == 48 && g.pitch == 256,
              "GETFB r=%d %ux%u pitch %u errno %d", r, g.width, g.height, g.pitch, errno);
        CHECK(g.handle != 0, "GETFB returned no handle to the master");
        if (g.handle) {
            struct drm_gem_close gc = { g.handle, 0 };
            CHECK(ioctl(fd, IOCTL_GEM_CLOSE, &gc) == 0, "GEM_CLOSE GETFB handle errno %d", errno);
        }
        memset(&g, 0, sizeof g);
        g.fb_id = fb.fb_id + 1000;
        errno = 0;
        CHECK(ioctl(fd, IOCTL_GETFB, &g) == -1 && errno == ENOENT,
              "GETFB unknown fb errno %d", errno);
        unsigned int fbid = fb.fb_id;
        CHECK(ioctl(fd, IOCTL_RMFB, &fbid) == 0, "RMFB errno %d", errno);
    }
    struct drm_gem_close ccl = { cc.handle, 0 };
    CHECK(ioctl(fd, IOCTL_GEM_CLOSE, &ccl) == 0, "GEM_CLOSE errno %d", errno);
    close(fd);
    printf("[dri-app] t17 %s fail=%d\n", g_fail == g0 ? "PASS" : "FAIL", g_fail - g0);
}

void kdri_app_driver(unsigned int test)
{
    printf("[dri-app] test %u start\n", test);
    switch (test) {
    case 1:
        test1();
        break;
    case 2:
        test1();
        test2();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 3:
        test1();
        test3();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 4:
        test1();
        test4();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 5:
        test1();
        test5();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 6:
        test1();
        test6();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 7:
        test1();
        test7();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 8:
        test1();
        test8();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 9:
        test1();
        test9();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 10:
        test1();
        test10();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 11:
        test1();
        test11();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 12:
        test1();
        test12();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 13:
        test1();
        test13();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 14:
        test1();
        test14();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 15:
        test1();
        test15();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 16:
        test1();
        test16();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    case 17:
        test1();
        test17();
        printf("[dri-app] all %s pass=%d fail=%d\n", g_fail ? "FAIL" : "PASS", g_pass, g_fail);
        break;
    default:
        printf("[dri-app] unknown test %u\n", test);
    }
    fflush(stdout);
}

// end of file.
