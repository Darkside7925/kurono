// kpw_stream.c: pw_stream over one kernel handle, part of kpw.c. everything here runs on the loop's thread or with its
// lock held, as with the real library.

struct kbuf {
    struct pw_buffer pub;
    struct spa_buffer buf;
    struct spa_meta meta[2];
    struct spa_data data;
    struct spa_chunk chunk;
    struct spa_meta_header header;
    struct spa_meta_region damage[KCAST_MAX_RECTS + 1];
    int state;                      // 0 free, 1 waiting for dequeue, 2 with the program
};
struct pw_stream {
    struct pw_core *core;
    struct pw_stream *next;
    char *name;
    struct pw_properties *props;
    struct spa_hook_list ev;
    enum pw_stream_state state;
    char error[96];
    int err;
    uint32_t id, flags;
    bool own_core;
    struct pw_context *own_ctx;

    struct spa_source *io, *kick;
    bool want_start, need_format, need_buffers, need_map, started, active, ended;
    uint32_t format, fps, fps_told;

    struct KcastRing *hdr;          // the first page, writable for `reading`
    uint8_t *map;                   // the whole ring, read only
    size_t map_len;
    // firefox asks fstat for the size and maps one picture at its own offset. the
    // kernel's handle has neither a size nor maps in the middle, so without a file-like
    // copy every picture is thrown away without a word; the program gets a copy in a memfd.
    int cfd;                        // -1 none
    uint8_t *copy;
    size_t copy_slot;
    uint32_t w, h, stride, slot_bytes, first_off, gen;

    uint32_t data_types;            // what the program takes, a mask of 1 << SPA_DATA_*
    bool want_header, want_damage;
    uint32_t damage_n;
    struct kbuf b[KCAST_SLOTS];
    bool have_bufs;
    uint64_t last_seq;
    int busy;                       // pw_stream_destroy from inside a callback waits for this
    bool dead;
    uint64_t delivered;             // since the last change of size or format
    uint64_t total, t_first;        // of the whole stream, for the line at its end
    uint64_t t_out, held_ns, held_max;   // how long the program kept each picture
};

static void st_kick(struct pw_stream *s) { spa_loop_utils_signal_event(s->core->ctx->loop->utils, s->kick); }

static void st_state(struct pw_stream *s, enum pw_stream_state n, int res, const char *why) {
    enum pw_stream_state old = s->state;
    if (old == n) return;
    if (why) snprintf(s->error, sizeof(s->error), "%s", why);
    if (n == PW_STREAM_STATE_ERROR) { s->err = res; say("stream error: %s (%d)", s->error, res); }
    s->state = n;
    dbg("state %s -> %s", pw_stream_state_as_string(old), pw_stream_state_as_string(n));
    if (n == PW_STREAM_STATE_ERROR) errno = -res;
    spa_hook_list_call(&s->ev, struct pw_stream_events, state_changed, 0, old, n,
                       n == PW_STREAM_STATE_ERROR ? s->error : NULL);
}

// what the program is reading: the kernel leaves that slot alone.
static void st_reading(struct pw_stream *s, uint32_t slot) {
    if (s->hdr) __atomic_store_n(&s->hdr->reading, slot, __ATOMIC_SEQ_CST);
}
static void st_drop_buffers(struct pw_stream *s) {
    if (!s->have_bufs) return;
    s->have_bufs = false;
    for (int i = 0; i < (int)KCAST_SLOTS; i++) {
        spa_hook_list_call(&s->ev, struct pw_stream_events, remove_buffer, 0, &s->b[i].pub);
        s->b[i].state = 0;
    }
    st_reading(s, ~0u);
}
static void st_unmap(struct pw_stream *s) {
    if (s->map) munmap(s->map, s->map_len);
    if (s->hdr) munmap(s->hdr, 4096);
    s->map = NULL;
    s->hdr = NULL;
    if (s->copy) { munmap(s->copy, s->copy_slot * KCAST_SLOTS); close(s->cfd); }
    s->copy = NULL;
    s->cfd = -1;
}
static void st_make_copy(struct pw_stream *s) {
    s->copy_slot = ((size_t)s->slot_bytes + 4095u) & ~(size_t)4095u;
    const size_t len = s->copy_slot * KCAST_SLOTS;
    s->cfd = memfd_create("kpw-pictures", MFD_CLOEXEC);
    if (s->cfd < 0) { say("no memfd for the pictures: %s", strerror(errno)); return; }
    void *m = ftruncate(s->cfd, (off_t)len) ? MAP_FAILED : mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, s->cfd, 0);
    if (m == MAP_FAILED) { say("no room for the pictures: %s", strerror(errno)); close(s->cfd); s->cfd = -1; return; }
    s->copy = m;
}
static int st_map(struct pw_stream *s) {
    st_unmap(s);
    int fd = s->core->ring_fd;
    struct KcastRing *h = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (h == MAP_FAILED) return -errno;
    uint64_t rows = (uint64_t)h->stride * h->h;
    uint64_t len = (uint64_t)h->first_slot_off + (uint64_t)h->slot_bytes * h->slots;
    if (h->version != KCAST_VERSION || h->slots != KCAST_SLOTS || !h->w || !h->h || h->stride < h->w * 4u ||
        rows > h->slot_bytes || len > (1ull << 30) || sizeof(struct KcastRing) > 4096) {
        munmap(h, 4096);
        return -EPROTO;
    }
    s->w = h->w; s->h = h->h; s->stride = h->stride;
    s->slot_bytes = h->slot_bytes;
    s->first_off = h->first_slot_off;
    s->gen = h->gen;
    s->map_len = (size_t)len;
    uint8_t *m = mmap(NULL, s->map_len, PROT_READ, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { int e = errno; munmap(h, 4096); return -e; }
    s->hdr = h;
    s->map = m;
    s->last_seq = 0;
    st_make_copy(s);
    dbg("ring %ux%u stride %u gen %u", s->w, s->h, s->stride, s->gen);
    return 0;
}

static int st_start(struct pw_stream *s) {
    struct KcastStart st = {s->id, s->fps};
    int r = ioctl(s->core->fd, KCAST_IOC_START, &st);
    if (r < 0 && s->core->ring_fd != s->core->fd) {         // the test rig: the same words over the socket
        uint32_t m[3] = {KCAST_IOC_START, st.id, st.max_fps};
        r = send(s->core->fd, m, sizeof(m), MSG_NOSIGNAL) == (ssize_t)sizeof(m) ? 0 : -1;
    }
    s->fps_told = s->fps;
    return r < 0 ? -errno : 0;
}
static void st_stop(struct pw_stream *s) {
    if (!s->started) return;
    s->started = false;
    if (ioctl(s->core->fd, KCAST_IOC_STOP, (unsigned long)s->id) < 0 && s->core->ring_fd != s->core->fd) {
        uint32_t m[3] = {KCAST_IOC_STOP, s->id, 0};
        ssize_t r = send(s->core->fd, m, sizeof(m), MSG_NOSIGNAL);
        (void)r;
    }
}

// ---- formats ----

static bool pod_has_id(const struct spa_pod *pod, uint32_t want) {
    uint32_t n = 0, choice = 0;
    struct spa_pod *v = spa_pod_get_values(pod, &n, &choice);
    if (!v || v->type != SPA_TYPE_Id || v->size < 4) return false;
    const uint32_t *x = SPA_POD_BODY_CONST(v);
    if (choice == SPA_CHOICE_None) n = 1;
    for (uint32_t i = 0; i < n; i++) if (x[i] == want) return true;
    return false;
}
static uint32_t pod_max_fps(const struct spa_pod *pod) {
    uint32_t n = 0, choice = 0, best = 0;
    struct spa_pod *v = spa_pod_get_values(pod, &n, &choice);
    if (!v || v->type != SPA_TYPE_Fraction || v->size < 8) return 0;
    const struct spa_fraction *f = SPA_POD_BODY_CONST(v);
    if (choice == SPA_CHOICE_None) n = 1;
    if (choice == SPA_CHOICE_Range || choice == SPA_CHOICE_Step) n = SPA_MIN(n, 3u);
    for (uint32_t i = 0; i < n; i++)
        if (f[i].denom) best = SPA_MAX(best, (f[i].num + f[i].denom - 1) / f[i].denom);
    return best;
}
static bool format_takes(const struct spa_pod *p, uint32_t video_format) {
    if (!p || !spa_pod_is_object_type(p, SPA_TYPE_OBJECT_Format)) return false;
    const struct spa_pod_prop *t = spa_pod_find_prop(p, NULL, SPA_FORMAT_mediaType);
    const struct spa_pod_prop *u = spa_pod_find_prop(p, NULL, SPA_FORMAT_mediaSubtype);
    const struct spa_pod_prop *f = spa_pod_find_prop(p, NULL, SPA_FORMAT_VIDEO_format);
    const struct spa_pod_prop *m = spa_pod_find_prop(p, NULL, SPA_FORMAT_VIDEO_modifier);
    if (!t || !u || !pod_has_id(&t->value, SPA_MEDIA_TYPE_video) || !pod_has_id(&u->value, SPA_MEDIA_SUBTYPE_raw)) return false;
    if (m && (m->flags & SPA_POD_PROP_FLAG_MANDATORY)) return false;       // a dma-buf only offer
    return !f || pod_has_id(&f->value, video_format);
}
// the ring is BGRx; a program that only knows BGRA gets the same bytes under that name. the size is the picture's own:
// a wish for another one is not refused, every program reads the real size from the format it is told.
static int pick_format(struct pw_stream *s, const struct spa_pod **params, uint32_t n) {
    static const uint32_t ours[] = {SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA};
    bool any = false;
    for (int k = 0; k < NELEM(ours); k++)
        for (uint32_t i = 0; i < n; i++) {
            if (!params[i] || !spa_pod_is_object_type(params[i], SPA_TYPE_OBJECT_Format)) continue;
            any = true;
            if (!format_takes(params[i], ours[k])) continue;
            uint32_t fps = 0;
            const struct spa_pod_prop *r = spa_pod_find_prop(params[i], NULL, SPA_FORMAT_VIDEO_maxFramerate);
            if (r) fps = pod_max_fps(&r->value);
            if (!fps && (r = spa_pod_find_prop(params[i], NULL, SPA_FORMAT_VIDEO_framerate))) fps = pod_max_fps(&r->value);
            s->format = ours[k];
            s->fps = SPA_CLAMP(fps ? fps : 60u, 1u, 240u);
            return 1;
        }
    return any ? -ENOTSUP : 0;
}
static void take_param(struct pw_stream *s, const struct spa_pod *p) {
    const struct spa_pod_prop *q;
    if (spa_pod_is_object_type(p, SPA_TYPE_OBJECT_ParamBuffers)) {
        if ((q = spa_pod_find_prop(p, NULL, SPA_PARAM_BUFFERS_dataType))) {
            uint32_t n = 0, choice = 0;
            struct spa_pod *v = spa_pod_get_values(&q->value, &n, &choice);
            if (v && v->type == SPA_TYPE_Int && v->size >= 4 && n) {
                const int32_t *x = SPA_POD_BODY_CONST(v);
                s->data_types = 0;
                if (choice == SPA_CHOICE_None) n = 1;
                for (uint32_t i = 0; i < n; i++) s->data_types |= (uint32_t)x[i];
            }
        }
        s->need_buffers = true;
    } else if (spa_pod_is_object_type(p, SPA_TYPE_OBJECT_ParamMeta)) {
        if (!(q = spa_pod_find_prop(p, NULL, SPA_PARAM_META_type))) return;
        if (pod_has_id(&q->value, SPA_META_Header)) s->want_header = true;
        if (pod_has_id(&q->value, SPA_META_VideoDamage)) {
            uint32_t n = 0, choice = 0, big = 0;
            const struct spa_pod_prop *z = spa_pod_find_prop(p, NULL, SPA_PARAM_META_size);
            struct spa_pod *v = z ? spa_pod_get_values(&z->value, &n, &choice) : NULL;
            if (v && v->type == SPA_TYPE_Int && v->size >= 4) {
                const int32_t *x = SPA_POD_BODY_CONST(v);
                if (choice == SPA_CHOICE_None) n = 1;
                for (uint32_t i = 0; i < n; i++) if (x[i] > 0) big = SPA_MAX(big, (uint32_t)x[i]);
            }
            s->damage_n = SPA_MIN(big / (uint32_t)sizeof(struct spa_meta_region), (uint32_t)KCAST_MAX_RECTS + 1);
            s->want_damage = s->damage_n > 0;
        }
        s->need_buffers = true;
    }
}
static void st_tell_format(struct pw_stream *s) {
    uint8_t space[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(space, sizeof(space));
    struct spa_rectangle size = SPA_RECTANGLE(s->w, s->h);
    struct spa_fraction any = SPA_FRACTION(0, 1), top = SPA_FRACTION(s->fps, 1), par = SPA_FRACTION(1, 1);
    struct spa_pod *p = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Format, SPA_PARAM_Format,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_Id(s->format),
        SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&any),
        SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_Fraction(&top),
        SPA_FORMAT_VIDEO_pixelAspectRatio, SPA_POD_Fraction(&par));
    dbg("format %s %ux%u up to %u fps", s->format == SPA_VIDEO_FORMAT_BGRx ? "BGRx" : "BGRA", s->w, s->h, s->fps);
    spa_hook_list_call(&s->ev, struct pw_stream_events, param_changed, 0, SPA_PARAM_Format, p);
}
static int st_make_buffers(struct pw_stream *s) {
    uint32_t type;
    if (s->data_types & (1u << SPA_DATA_MemFd)) type = SPA_DATA_MemFd;
    else if (s->data_types & (1u << SPA_DATA_MemPtr)) type = SPA_DATA_MemPtr;
    else return -ENOTSUP;
    for (int i = 0; i < (int)KCAST_SLOTS; i++) {
        struct kbuf *k = &s->b[i];
        void *user = k->pub.user_data;
        memset(k, 0, sizeof(*k));
        k->pub.user_data = user;
        k->pub.buffer = &k->buf;
        k->buf.metas = k->meta;
        k->buf.datas = &k->data;
        k->buf.n_datas = 1;
        uint32_t m = 0;
        if (s->want_header) k->meta[m++] = (struct spa_meta){SPA_META_Header, sizeof(k->header), &k->header};
        if (s->want_damage) k->meta[m++] = (struct spa_meta){SPA_META_VideoDamage, s->damage_n * (uint32_t)sizeof(k->damage[0]), k->damage};
        k->buf.n_metas = m;
        uint32_t off = s->first_off + (uint32_t)i * s->slot_bytes;
        k->data.type = type;
        k->data.flags = SPA_DATA_FLAG_READABLE;
        k->data.fd = type == SPA_DATA_MemFd ? s->core->ring_fd : -1;
        k->data.mapoffset = type == SPA_DATA_MemFd ? off : 0;
        k->data.maxsize = s->slot_bytes;
        k->data.data = type == SPA_DATA_MemPtr || (s->flags & PW_STREAM_FLAG_MAP_BUFFERS) ? s->map + off : NULL;
        k->data.chunk = &k->chunk;
        k->chunk.stride = (int32_t)s->stride;
        k->chunk.size = s->stride * s->h;
    }
    s->have_bufs = true;
    for (int i = 0; i < (int)KCAST_SLOTS && s->have_bufs; i++)
        spa_hook_list_call(&s->ev, struct pw_stream_events, add_buffer, 0, &s->b[i].pub);
    return 0;
}

// ---- pictures ----

static int st_with_program(struct pw_stream *s) {
    for (int i = 0; i < (int)KCAST_SLOTS; i++) if (s->b[i].state == 2) return 1;
    return 0;
}
static void st_deliver(struct pw_stream *s) {
    if (s->state != PW_STREAM_STATE_STREAMING || !s->active || !s->have_bufs || !s->hdr || st_with_program(s)) return;
    struct KcastRing *h = s->hdr;
    uint32_t n = __atomic_load_n(&h->newest, __ATOMIC_ACQUIRE);
    if (n >= KCAST_SLOTS) return;
    // mark the slot, then look again: a slot that is still the newest after the mark was not being written.
    for (int tries = 0;; tries++) {
        st_reading(s, n);
        uint32_t again = __atomic_load_n(&h->newest, __ATOMIC_SEQ_CST);
        if (again == n) break;
        if (again >= KCAST_SLOTS || tries > 100) { st_reading(s, ~0u); return; }
        n = again;
    }
    uint64_t seq = h->slot[n].seq;
    bool waiting = false;
    for (int i = 0; i < (int)KCAST_SLOTS; i++) {
        waiting |= s->b[i].state == 1;
        if (s->b[i].state == 1 && i != (int)n) s->b[i].state = 0;     // never fetched, a newer one takes its place
    }
    if (seq == s->last_seq && s->delivered) {
        if (!waiting) st_reading(s, ~0u);
        return;
    }
    struct kbuf *k = &s->b[n];
    if (s->copy) {
        uint8_t *to = s->copy + (size_t)n * s->copy_slot;
        memcpy(to, s->map + s->first_off + (size_t)n * s->slot_bytes, (size_t)s->stride * s->h);
        if (k->data.type == SPA_DATA_MemFd) {
            k->data.fd = s->cfd;
            k->data.mapoffset = (uint32_t)((size_t)n * s->copy_slot);
        }
        if (k->data.data) k->data.data = to;
    }
    k->chunk.offset = 0;
    k->chunk.size = s->stride * s->h;
    k->chunk.stride = (int32_t)s->stride;
    k->chunk.flags = 0;
    k->header.flags = 0;
    k->header.offset = 0;
    k->header.pts = (int64_t)h->slot[n].t_ns;
    k->header.dts_offset = 0;
    k->header.seq = seq;
    k->pub.time = now_ns();
    if (s->want_damage) {
        uint32_t c = SPA_MIN(h->slot[n].nrects, (uint32_t)KCAST_MAX_RECTS);
        memset(k->damage, 0, sizeof(k->damage));
        // the rects only tell the change since the picture before: after a skipped one, or with too little room,
        // everything counts as changed.
        if (!s->delivered || seq != s->last_seq + 1 || waiting || c == 0 || c > s->damage_n) {
            k->damage[0].region = SPA_REGION(0, 0, s->w, s->h);
        } else {
            for (uint32_t i = 0; i < c; i++)
                k->damage[i].region = SPA_REGION((int32_t)h->slot[n].rect[i].x, (int32_t)h->slot[n].rect[i].y,
                                                 h->slot[n].rect[i].w, h->slot[n].rect[i].h);
        }
    }
    s->last_seq = seq;
    if (!s->total++) { s->t_first = now_ns(); say("first picture %ux%u", s->w, s->h); }
    s->delivered++;
    k->state = 1;
    spa_hook_list_call_simple(&s->ev, struct pw_stream_events, process, 0);
}

static void st_sum(struct pw_stream *s, const char *why) {
    if (s->total) say("%s after %llu pictures in %llu ms", why, (unsigned long long)s->total, (unsigned long long)((now_ns() - s->t_first) / 1000000));
    if (s->total) say("the program had each for %llu us, the longest %llu us", (unsigned long long)(s->held_ns / s->total / 1000), (unsigned long long)(s->held_max / 1000));
    s->held_ns = s->held_max = 0;
    s->total = 0;
}
static void st_end(struct pw_stream *s, const char *why) {
    if (s->ended) return;
    s->ended = true;
    st_sum(s, why);
    if (s->io) { spa_loop_utils_destroy_source(s->core->ctx->loop->utils, s->io); s->io = NULL; }
    s->started = false;
    st_drop_buffers(s);
    st_state(s, PW_STREAM_STATE_UNCONNECTED, 0, NULL);
}
static void st_fail(struct pw_stream *s, int res, const char *why) {
    st_stop(s);
    if (s->io) { spa_loop_utils_destroy_source(s->core->ctx->loop->utils, s->io); s->io = NULL; }
    st_drop_buffers(s);
    st_state(s, PW_STREAM_STATE_ERROR, res, why);
}
static void st_free(struct pw_stream *s) {
    st_unmap(s);
    pw_properties_free(s->props);
    free(s->name);
    free(s);
}

static void st_step(void *data, uint64_t count);
static void st_io(void *data, int fd, uint32_t mask) {
    struct pw_stream *s = data;
    struct KcastEvent ev;
    bool ended = false;
    for (int i = 0; i < 64; i++) {
        ssize_t r = read(fd, &ev, sizeof(ev));
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == EAGAIN) break;
        if (r != (ssize_t)sizeof(ev)) { ended = true; break; }
        if (ev.type == KCAST_EV_SIZE) s->need_map = true;
        if (ev.type == KCAST_EV_ENDED) { ended = true; break; }
    }
    if (mask & (SPA_IO_ERR | SPA_IO_HUP)) ended = true;
    s->busy++;
    if (ended) st_end(s, "the kernel ended it");
    else st_step(s, 0);
    s->busy--;
    if (s->dead && !s->busy) st_free(s);
}
static void st_step(void *data, uint64_t count) {
    struct pw_stream *s = data;
    int r;
    (void)count;
    s->busy++;
    if (s->want_start && !s->dead) {
        s->want_start = false;
        if ((r = st_start(s)) < 0) { st_fail(s, r, "the kernel does not start this stream"); goto out; }
        s->started = true;
        if ((r = st_map(s)) < 0) { st_fail(s, r, "cannot map the pictures"); goto out; }
        s->io = spa_loop_utils_add_io(s->core->ctx->loop->utils, s->core->fd, SPA_IO_IN, false, st_io, s);
        if (!s->io) { st_fail(s, -errno, "cannot watch the stream"); goto out; }
        s->need_format = true;
        st_state(s, PW_STREAM_STATE_PAUSED, 0, NULL);
    }
    if (s->dead || s->ended || !s->started || s->state == PW_STREAM_STATE_ERROR) goto out;
    if (s->fps != s->fps_told) { st_start(s); s->need_format = true; }       // a new pace, the stream goes on
    if ((s->need_map || s->need_format || s->need_buffers) && st_with_program(s)) goto out;   // queue_buffer kicks again
    if (s->need_map) {
        s->need_map = false;
        struct KcastRing *h = mmap(NULL, 4096, PROT_READ, MAP_SHARED, s->core->ring_fd, 0);
        uint32_t gen = h == MAP_FAILED ? 0 : h->gen;
        if (h != MAP_FAILED) munmap(h, 4096);
        if (gen != s->gen) {
            uint32_t ow = s->w, oh = s->h;
            st_drop_buffers(s);
            if ((r = st_map(s)) < 0) { st_fail(s, r, "cannot map the pictures"); goto out; }
            if (ow != s->w || oh != s->h) s->need_format = true;
            else s->need_buffers = true;
        }
    }
    for (int round = 0; round < 4 && (s->need_format || s->need_buffers); round++) {
        if (s->need_format) {
            s->need_format = false;
            st_drop_buffers(s);
            st_tell_format(s);      // the program answers with pw_stream_update_params from in there
            if (s->dead || s->ended) goto out;
            s->need_buffers = true;
        }
        if (s->need_format) continue;
        s->need_buffers = false;
        st_drop_buffers(s);
        s->last_seq = 0;
        s->delivered = 0;
        if ((r = st_make_buffers(s)) < 0) { st_fail(s, r, "no buffer type both sides know"); goto out; }
        if (s->dead || s->ended) goto out;
    }
    if (s->active) st_state(s, PW_STREAM_STATE_STREAMING, 0, NULL);
    if (!s->dead) st_deliver(s);
out:
    s->busy--;
    if (s->dead && !s->busy) st_free(s);
}

SPA_EXPORT struct pw_stream *pw_stream_new(struct pw_core *core, const char *name, struct pw_properties *props) {
    struct pw_stream *s = calloc(1, sizeof(*s));
    if (!core || !s) { pw_properties_free(props); free(s); errno = core ? ENOMEM : EINVAL; return NULL; }
    s->core = core;
    s->name = strdup(name ? name : "stream");
    s->props = props ? props : pw_properties_new_dict(NULL);
    s->id = SPA_ID_INVALID;
    s->data_types = (1u << SPA_DATA_MemFd) | (1u << SPA_DATA_MemPtr);
    s->want_header = true;
    spa_hook_list_init(&s->ev);
    s->kick = spa_loop_utils_add_event(core->ctx->loop->utils, st_step, s);
    if (!s->kick) { st_free(s); errno = ENOMEM; return NULL; }
    s->next = core->streams;
    core->streams = s;
    return s;
}
SPA_EXPORT void pw_stream_add_listener(struct pw_stream *s, struct spa_hook *h, const struct pw_stream_events *e, void *d) {
    spa_hook_list_append(&s->ev, h, e, d);
}
SPA_EXPORT int pw_stream_connect(struct pw_stream *s, enum pw_direction dir, uint32_t target, enum pw_stream_flags flags,
                                 const struct spa_pod **params, uint32_t n) {
    static int said;
    if (dir != PW_DIRECTION_INPUT) { kpw_missing("a stream that sends", &said); return -ENOTSUP; }
    if (s->state != PW_STREAM_STATE_UNCONNECTED || s->ended || s->started) return -EBUSY;
    const char *t = pw_properties_get(s->props, PW_KEY_TARGET_OBJECT);
    if (target == PW_ID_ANY && t) target = (uint32_t)strtoul(t, NULL, 10);
    s->id = target == PW_ID_ANY ? 0 : target;           // 0: whatever stream the handle is for
    s->flags = flags;
    s->active = !(flags & PW_STREAM_FLAG_INACTIVE);
    int r = pick_format(s, params, n);
    st_state(s, PW_STREAM_STATE_CONNECTING, 0, NULL);
    if (r < 0) { st_fail(s, r, "no more input formats"); return 0; }
    if (!r) { s->format = SPA_VIDEO_FORMAT_BGRx; s->fps = 60; }
    for (uint32_t i = 0; i < n; i++) if (params[i]) take_param(s, params[i]);
    s->want_start = true;
    dbg("connect to %u, up to %u fps", s->id, s->fps);
    st_kick(s);
    return 0;
}
SPA_EXPORT int pw_stream_update_params(struct pw_stream *s, const struct spa_pod **params, uint32_t n) {
    uint32_t f = s->format, fps = s->fps;
    int r = pick_format(s, params, n);
    if (r < 0) { st_fail(s, r, "no more input formats"); return 0; }
    if (r > 0 && (f != s->format || fps != s->fps)) s->need_format = true;
    for (uint32_t i = 0; i < n; i++) if (params[i]) take_param(s, params[i]);
    if (s->need_format || s->need_buffers) st_kick(s);
    return 0;
}
SPA_EXPORT struct pw_buffer *pw_stream_dequeue_buffer(struct pw_stream *s) {
    for (int i = 0; s->have_bufs && i < (int)KCAST_SLOTS; i++)
        if (s->b[i].state == 1) { s->b[i].state = 2; s->t_out = now_ns(); return &s->b[i].pub; }
    errno = EPIPE;
    return NULL;
}
static int st_give_back(struct pw_stream *s, struct pw_buffer *b, int to) {
    if (!b) return -EINVAL;
    struct kbuf *k = SPA_CONTAINER_OF(b, struct kbuf, pub);
    if (k < s->b || k >= s->b + KCAST_SLOTS || k->state != 2) return -EINVAL;
    k->state = to;
    if (to == 0) {
        uint64_t held = now_ns() - s->t_out;
        s->held_ns += held;
        if (held > s->held_max) s->held_max = held;
        st_reading(s, ~0u);
        st_kick(s);                 // something newer may have come meanwhile
    }
    return 0;
}
SPA_EXPORT int pw_stream_queue_buffer(struct pw_stream *s, struct pw_buffer *b) { return st_give_back(s, b, 0); }
SPA_EXPORT int pw_stream_return_buffer(struct pw_stream *s, struct pw_buffer *b) { return st_give_back(s, b, 1); }
SPA_EXPORT int pw_stream_set_active(struct pw_stream *s, bool on) {
    s->active = on;
    if (!on && s->state == PW_STREAM_STATE_STREAMING) st_state(s, PW_STREAM_STATE_PAUSED, 0, NULL);
    if (on && s->have_bufs) st_kick(s);
    return 0;
}
SPA_EXPORT int pw_stream_flush(struct pw_stream *s, bool drain) {
    for (int i = 0; i < (int)KCAST_SLOTS; i++) if (s->b[i].state == 1) { s->b[i].state = 0; st_reading(s, ~0u); }
    if (drain) spa_hook_list_call_simple(&s->ev, struct pw_stream_events, drained, 0);
    return 0;
}
// the kernel stops the stream here and its mark on the screen goes: a stream that ended is asked for again.
SPA_EXPORT int pw_stream_disconnect(struct pw_stream *s) {
    if (s->state == PW_STREAM_STATE_UNCONNECTED) return 0;
    s->want_start = false;
    st_sum(s, "the program stopped");
    if (s->io) { spa_loop_utils_destroy_source(s->core->ctx->loop->utils, s->io); s->io = NULL; }
    st_drop_buffers(s);
    st_stop(s);
    s->ended = true;
    st_state(s, PW_STREAM_STATE_UNCONNECTED, 0, NULL);
    return 0;
}
SPA_EXPORT void pw_stream_destroy(struct pw_stream *s) {
    if (!s || s->dead) return;
    s->busy++;
    spa_hook_list_call_simple(&s->ev, struct pw_stream_events, destroy, 0);
    pw_stream_disconnect(s);
    for (struct pw_stream **p = &s->core->streams; *p; p = &(*p)->next)
        if (*p == s) { *p = s->next; break; }
    spa_loop_utils_destroy_source(s->core->ctx->loop->utils, s->kick);
    spa_hook_list_clean(&s->ev);
    s->dead = true;
    if (!--s->busy) st_free(s);
}
SPA_EXPORT const char *pw_stream_state_as_string(enum pw_stream_state st) {
    switch (st) {
    case PW_STREAM_STATE_ERROR: return "error";
    case PW_STREAM_STATE_UNCONNECTED: return "unconnected";
    case PW_STREAM_STATE_CONNECTING: return "connecting";
    case PW_STREAM_STATE_PAUSED: return "paused";
    case PW_STREAM_STATE_STREAMING: return "streaming";
    }
    return "invalid-state";
}
SPA_EXPORT enum pw_stream_state pw_stream_get_state(struct pw_stream *s, const char **error) {
    if (error) *error = s->state == PW_STREAM_STATE_ERROR ? s->error : NULL;
    return s->state;
}
SPA_EXPORT int pw_stream_set_error(struct pw_stream *s, int res, const char *fmt, ...) {
    char why[96] = "";
    va_list ap;
    va_start(ap, fmt);
    if (fmt) vsnprintf(why, sizeof(why), fmt, ap);
    va_end(ap);
    if (res < 0) st_fail(s, res, why);
    return res;
}
SPA_EXPORT const char *pw_stream_get_name(struct pw_stream *s) { return s->name; }
SPA_EXPORT struct pw_core *pw_stream_get_core(struct pw_stream *s) { return s->core; }
SPA_EXPORT const struct pw_properties *pw_stream_get_properties(struct pw_stream *s) { return s->props; }
SPA_EXPORT int pw_stream_update_properties(struct pw_stream *s, const struct spa_dict *d) { return pw_properties_update(s->props, d); }
SPA_EXPORT uint32_t pw_stream_get_node_id(struct pw_stream *s) { return s->started ? s->id : SPA_ID_INVALID; }
SPA_EXPORT uint64_t pw_stream_get_nsec(struct pw_stream *s) { (void)s; return now_ns(); }
SPA_EXPORT int pw_stream_get_time_n(struct pw_stream *s, struct pw_time *t, size_t size) {
    struct pw_time x;
    memset(&x, 0, sizeof(x));
    x.now = (int64_t)now_ns();
    x.rate = SPA_FRACTION(1, 1000000000);
    x.ticks = (uint64_t)x.now;
    x.avail_buffers = KCAST_SLOTS;
    for (int i = 0; i < (int)KCAST_SLOTS; i++) x.queued_buffers += s->b[i].state == 1;
    memcpy(t, &x, SPA_MIN(size, sizeof(x)));
    return 0;
}
SPA_EXPORT bool pw_stream_is_driving(struct pw_stream *s) { (void)s; return false; }
SPA_EXPORT bool pw_stream_is_lazy(struct pw_stream *s) { (void)s; return false; }
