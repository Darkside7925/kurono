// pwtest FD NODE SECONDS [fps]: walks libpipewire the way libwebrtc's shared_screencast_stream.cc does, step for step
// (also the unlocked wait at the end), and checks every picture. built against the official headers.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
static struct pw_thread_loop *L;
static struct pw_stream *S;
static struct spa_source *reneg;
static int sync_seq, got_info, frames, bad, gaps, sizes, W, H, state_end, damage, fmt, fps_want = 60, fps_seen;
static uint64_t last_seq;
static struct spa_video_info_raw info;
static void on_info(void *d, const struct pw_core_info *i) { got_info = 1; printf("core info, version %s\n", i->version); }
static void on_done(void *d, uint32_t id, int seq) { if (id == PW_ID_CORE && seq == sync_seq) pw_thread_loop_signal(L, false); }
static void on_error(void *d, uint32_t id, int seq, int res, const char *m) { printf("core error %s\n", m); }
static void on_state(void *d, enum pw_stream_state o, enum pw_stream_state n, const char *e) {
    printf("state %s -> %s %s\n", pw_stream_state_as_string(o), pw_stream_state_as_string(n), e ? e : "");
    if (n == PW_STREAM_STATE_UNCONNECTED || n == PW_STREAM_STATE_ERROR) state_end = 1;
}
static void on_param(void *d, uint32_t id, const struct spa_pod *f) {
    if (!f || id != SPA_PARAM_Format) return;
    spa_format_video_raw_parse(f, &info);
    W = info.size.width; H = info.size.height; fmt = info.format; sizes++; last_seq = 0;
    fps_seen = info.max_framerate.num / info.max_framerate.denom;
    printf("format %d %dx%d max %u/%u\n", fmt, W, H, info.max_framerate.num, info.max_framerate.denom);
    uint8_t buf[2048];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    const struct spa_pod *p[4];
    p[0] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_size, SPA_POD_Int(W * H * 4),
        SPA_PARAM_BUFFERS_stride, SPA_POD_Int(W * 4), SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(8, 1, 32),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemFd));
    p[1] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
        SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
    p[2] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoCrop),
        SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_region)));
    p[3] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoDamage),
        SPA_PARAM_META_size, SPA_POD_CHOICE_RANGE_Int(sizeof(struct spa_meta_region) * 16, sizeof(struct spa_meta_region), sizeof(struct spa_meta_region) * 16));
    pw_stream_update_params(S, p, 4);
}
static void on_process(void *d) {
    struct pw_buffer *n = pw_stream_dequeue_buffer(S), *b = NULL;
    while (n) { b = n; n = pw_stream_dequeue_buffer(S); if (n) pw_stream_queue_buffer(S, b); }
    if (!b) return;
    struct spa_buffer *sb = b->buffer;
    struct spa_data *x = &sb->datas[0];
    struct spa_meta_header *hd = spa_buffer_find_meta_data(sb, SPA_META_Header, sizeof *hd);
    struct spa_meta *dm = spa_buffer_find_meta(sb, SPA_META_VideoDamage);
    struct spa_meta_region *r;
    if (dm) spa_meta_for_each(r, dm) { if (!spa_meta_region_is_valid(r)) break; damage++; }
    if (x->type != SPA_DATA_MemFd || !x->chunk->size || !hd) { bad++; goto out; }
    // as firefox 142 and later (pipewire_utils.cc, ScopedBuf::initialize)
    struct stat fs;
    if (fstat(x->fd, &fs) || (int64_t)x->mapoffset + x->maxsize > (int64_t)fs.st_size) { printf("dropped: file of %lld bytes\n", (long long)fs.st_size); bad++; goto out; }
    uint8_t *m = mmap(NULL, x->maxsize, PROT_READ, MAP_PRIVATE, x->fd, x->mapoffset);
    if (m == MAP_FAILED) { bad++; goto out; }
    const uint32_t *px = (const uint32_t *)m;
    int st = x->chunk->stride / 4;
#define AT(x_, y_) (px[(y_) * st + (x_)] & 0xFFFFFF)
    unsigned top = 0, bot = 0;
    for (int i = 0; i < 8; i++) { top |= (AT(i * 32 + 16, 16) == 0xFFFFFF) << i; bot |= (AT(i * 32 + 16, H - 16) == 0xFFFFFF) << i; }
    int ok = top == bot && top == (hd->seq & 255) && AT(W / 4, 60) == 0xE02020 && AT(W * 3 / 4, 60) == 0x20C020 &&
             AT(W / 4, H - 60) == 0x2040E0 && AT(W * 3 / 4, H - 60) == 0xF0F0F0;
    if (!ok) bad++;
    if (last_seq && hd->seq != last_seq + 1) gaps++;
    last_seq = hd->seq;
    munmap(m, x->maxsize);
    frames++;
out:
    pw_stream_queue_buffer(S, b);
}
static int offer(struct spa_pod_builder *b, const struct spa_pod **p) {
    uint32_t f[] = {SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBA, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_RGBx};
    struct spa_rectangle lo = {1, 1}, hi = {UINT32_MAX, UINT32_MAX};
    struct spa_fraction r = {fps_want, 1}, r0 = {0, 1};
    for (int i = 0; i < 4; i++)
        p[i] = spa_pod_builder_add_object(b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format, SPA_POD_Id(f[i]),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&lo, &lo, &hi), SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&r, &r0, &r),
            SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&r, &r0, &r));
    return 4;
}
static void on_reneg(void *d, uint64_t n) {
    uint8_t buf[4096];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    const struct spa_pod *p[4];
    pw_thread_loop_lock(L);
    pw_stream_update_params(S, p, offer(&b, p));
    pw_thread_loop_unlock(L);
}
int main(int c, char **v) {
    int fd = atoi(v[1]), node = atoi(v[2]), sec = atoi(v[3]), newfps = c > 4 ? atoi(v[4]) : 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    pw_init(NULL, NULL);
    printf("library %s\n", pw_get_library_version());
    static struct pw_core_events ce = {PW_VERSION_CORE_EVENTS, .info = on_info, .done = on_done, .error = on_error};
    static struct pw_stream_events se = {PW_VERSION_STREAM_EVENTS, .state_changed = on_state, .param_changed = on_param, .process = on_process};
    static struct spa_hook ch, sh;
    L = pw_thread_loop_new("pipewire-main-loop", NULL);
    struct pw_context *ctx = pw_context_new(pw_thread_loop_get_loop(L), NULL, 0);
    if (pw_thread_loop_start(L) < 0) return 2;
    pw_thread_loop_lock(L);
    struct pw_core *core = pw_context_connect_fd(ctx, fcntl(fd, F_DUPFD_CLOEXEC, 0), NULL, 0);
    if (!core) return 3;
    pw_core_add_listener(core, &ch, &ce, NULL);
    reneg = pw_loop_add_event(pw_thread_loop_get_loop(L), on_reneg, NULL);
    sync_seq = pw_core_sync(core, PW_ID_CORE, sync_seq);
    pw_thread_loop_wait(L);
    S = pw_stream_new(core, "webrtc-consume-stream", pw_properties_new_string("pipewire.client.reuse=1"));
    pw_stream_add_listener(S, &sh, &se, NULL);
    uint8_t buf[4096];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    const struct spa_pod *p[4];
    int r = pw_stream_connect(S, PW_DIRECTION_INPUT, node, PW_STREAM_FLAG_AUTOCONNECT, p, offer(&b, p));
    pw_thread_loop_unlock(L);
    printf("connect %d\n", r);
    for (int i = 0; i < sec * 10 && !state_end; i++) {
        usleep(100000);
        if (newfps && i == sec * 5) { fps_want = newfps; pw_loop_signal_event(pw_thread_loop_get_loop(L), reneg); }
    }
    pw_thread_loop_wait(L);
    pw_thread_loop_stop(L);
    pw_stream_disconnect(S);
    pw_stream_destroy(S);
    pw_core_disconnect(core);
    pw_context_destroy(ctx);
    pw_thread_loop_destroy(L);
    close(fd);
    printf("frames=%d bad=%d gaps=%d formats=%d damage=%d info=%d maxfps=%d %s\n", frames, bad, gaps, sizes, damage, got_info, fps_seen,
           frames > 10 && !bad && got_info ? "PASS" : "FAIL");
    return !(frames > 10 && !bad && got_info);
}
