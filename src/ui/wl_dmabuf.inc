// wl_dmabuf.inc - gpu buffers in the compositor: linux-dmabuf v4 feedback (how mesa learns which device and which
// layouts to use) and held commits. part of wayland_server.cpp.
//
// a client commits a gpu buffer long before the gpu has finished it, and on virtio-gpu the picture is not even in the
// buffer's pages until it is fetched from the host. so a commit of a dma-buf is held: the kernel asks the container
// (LXDRI_FDOP_CPU_READ), nobody sleeps, and the answer applies the commit. one commit per surface is on its way, the
// newest one behind it waits, older ones between them are released unseen. a surface whose answer never comes shows
// its last picture; nothing else on the desktop notices.

static uint32_t g_dma_lost;                 // bit per render server whose container died: its held commits are over

using WlDamage = decltype(Object::damage);
struct HeldCommit {
    bool     used, next;
    Client*  c;
    uint32_t cgen, surf, buf, ticket, ms;
    WlDamage dmg;
    uint32_t nbuf;
    WlDamage ndmg;
};
static HeldCommit g_held[64];
static uint32_t   g_held_seq;

static HeldCommit* held_find(Client* c, uint32_t surf) {
    for (HeldCommit& h : g_held)
        if (h.used && h.c == c && h.cgen == c->generation && h.surf == surf) return &h;
    return nullptr;
}

static void held_release(Client* c, uint32_t buf) {
    Object* b = buf ? find_obj(c, buf) : nullptr;
    if (b && b->iface == WL_BUFFER) send_event(c, buf, 0, nullptr, 0);
}

static void held_drop(HeldCommit* h, bool release) {
    if (release) { held_release(h->c, h->buf); if (h->next) held_release(h->c, h->nbuf); }
    h->used = false;
}

// an object the client destroyed must not be found again under a reused id
static void held_forget(Client* c, Object& o) {
    for (HeldCommit& h : g_held) {
        if (!h.used || h.c != c) continue;
        if (o.iface == WL_SURFACE && h.surf == o.id) h.used = false;
        if (o.iface == WL_BUFFER) {
            if (h.buf == o.id) h.buf = 0;
            if (h.nbuf == o.id) h.nbuf = 0;
        }
    }
}
static void held_forget_client(Client* c) {
    for (HeldCommit& h : g_held) if (h.used && h.c == c) h.used = false;
}

// the held commit becomes the surface's state. what the client has already attached for its next commit is put
// back afterwards.
static void held_apply(HeldCommit* h, int64_t result) {
    Client* c = h->c;
    Object* surf = find_obj(c, h->surf);
    Object* buf = h->buf ? find_obj(c, h->buf) : nullptr;
    if (g_wltrace) {
        static int s_n;
        if (s_n++ < 40) {
            uint64_t ph = buf ? KldDri::DmabufFrame(buf->dmabuf_id, (uint32_t)(((uint64_t)buf->buf_stride * (buf->height / 2)) >> 12)) : 0;
            SerialLogger::Log("[wl-dma] surface "); SerialLogger::LogDec((int)h->surf); SerialLogger::Log(" buffer "); SerialLogger::LogDec((int)h->buf);
            SerialLogger::Log(" "); SerialLogger::LogDec(buf ? buf->width : 0); SerialLogger::Log("x"); SerialLogger::LogDec(buf ? buf->height : 0);
            SerialLogger::Log(" result "); SerialLogger::LogDec((int)result); SerialLogger::Log(" middle ");
            SerialLogger::LogHex(ph ? *(uint64_t*)PMM::PhysToVirt(ph) : 0); SerialLogger::Log("\r\n");
        }
    }
    if (surf && surf->iface == WL_SURFACE && buf && buf->iface == WL_BUFFER) {
        if (result < 0) {
            held_release(c, h->buf);        // the pixels never came: keep the last picture
            static uint32_t s_log;
            if (s_log < 12) {
                s_log++;
                SerialLogger::Log("[wl-dma] a commit was dropped: "); SerialLogger::LogDec((int)result);
                SerialLogger::Log(" surface "); SerialLogger::LogDec((int)h->surf); SerialLogger::Log("\r\n");
            }
        } else {
            uint32_t pb = surf->pending_buffer_id; bool ap = surf->attach_pending; WlDamage pd = surf->damage;
            surf->pending_buffer_id = h->buf; surf->attach_pending = true; surf->damage = h->dmg;
            commit_surface(c, surf);
            surf->pending_buffer_id = pb; surf->attach_pending = ap; surf->damage = pd;
        }
    }
    if (h->next) { h->buf = h->nbuf; h->dmg = h->ndmg; h->next = false; h->ticket = 0; h->ms = g_now_ms; }
    else h->used = false;
}

// ask for the pixels the commit changed. false = no room for the question right now, asked again at the next frame.
static bool held_ask(HeldCommit* h) {
    while (h->used) {
        Client* c = h->c;
        Object* surf = find_obj(c, h->surf);
        Object* buf = h->buf ? find_obj(c, h->buf) : nullptr;
        if (!surf || !buf || buf->iface != WL_BUFFER || !buf->dmabuf_id) { held_apply(h, -9); continue; }
        int x = 0, y = 0, w = buf->width, hh = buf->height;
        if (surf->shadow_filled && surf->shadow && surf->shadow_w == w && surf->shadow_h == hh) {
            if (!h->dmg.valid) { held_apply(h, 0); continue; }
            int x0 = h->dmg.x, y0 = h->dmg.y, x1 = x0 + h->dmg.w, y1 = y0 + h->dmg.h;
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > w) x1 = w;
            if (y1 > hh) y1 = hh;
            if (x1 <= x0 || y1 <= y0) { held_apply(h, 0); continue; }
            x = x0; y = y0; w = x1 - x0; hh = y1 - y0;
        }
        uint32_t cfd = KldDri::DmabufCfd(buf->dmabuf_id);
        if (!cfd) { held_apply(h, -19); continue; }
        if (!++g_held_seq) ++g_held_seq;
        h->ticket = g_held_seq; h->ms = Timer::GetRealMs();
        int rc = KldDri::KSubmit(LXDRI_FDOP_CPU_READ, cfd, (uint32_t)x | (uint64_t)(uint32_t)y << 32,
                                 (uint32_t)w | (uint64_t)(uint32_t)hh << 32, h->ticket,
                                 buf->buf_stride, buf->buf_offset);
        if (rc >= 0) return true;
        h->ticket = 0;
        if (rc == -11) return false;
        held_apply(h, rc);
    }
    return true;
}

static void damage_join(WlDamage& a, const WlDamage& b) {
    if (!b.valid) return;
    if (!a.valid) { a = b; return; }
    int x1 = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w, y1 = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
    if (b.x < a.x) a.x = b.x;
    if (b.y < a.y) a.y = b.y;
    a.w = x1 - a.x; a.h = y1 - a.y;
}

// wl_surface.commit: true = held, nothing left to do now.
static bool held_commit(Client* c, Object* surf) {
    if (!surf->attach_pending) return false;
    HeldCommit* h = held_find(c, surf->id);
    Object* buf = surf->pending_buffer_id ? find_obj(c, surf->pending_buffer_id) : nullptr;
    if (!buf || buf->iface != WL_BUFFER || !buf->dmabuf_id || !GpuEnv::Hardware()) {
        if (h) held_drop(h, true);
        return false;
    }
    if (h) {
        if (h->next && h->nbuf != buf->id) held_release(c, h->nbuf);
        if (!h->next) h->ndmg.valid = false;
        h->next = true; h->nbuf = buf->id;
        damage_join(h->ndmg, surf->damage);
    } else {
        for (HeldCommit& e : g_held) if (!e.used) { h = &e; break; }
        if (!h) return false;               // 64 gpu surfaces at once: this frame is shown as it is
        memset(h, 0, sizeof(*h));
        h->used = true; h->c = c; h->cgen = c->generation; h->surf = surf->id; h->buf = buf->id;
        h->dmg = surf->damage; h->ms = Timer::GetRealMs();
        surf->attach_pending = false; surf->damage.valid = false;
        held_ask(h);
        return true;
    }
    surf->attach_pending = false; surf->damage.valid = false;
    return true;
}

// each present and each idle round: ask again what found no room, give up on what was never answered
static void held_tick() {
    uint32_t gone = __atomic_exchange_n(&g_dma_lost, 0u, __ATOMIC_ACQ_REL);
    uint32_t now = Timer::GetRealMs();
    for (HeldCommit& h : g_held) {
        if (!h.used) continue;
        if (!h.c->in_use || h.c->generation != h.cgen) { h.used = false; continue; }
        Object* hb = gone && h.buf ? find_obj(h.c, h.buf) : nullptr;
        bool lost = gone && (!hb || (gone & (hb->dmabuf_id & KldDri::TAG ? 2u : 1u)));
        if (lost || (h.ticket && now - h.ms > 6000)) held_apply(&h, lost ? -19 : -110);
        if (h.used && !h.ticket) held_ask(&h);
    }
}

// feedback
// xr24 and ar24, linear: the compositor reads the pages itself. a table page of 16-byte entries, format + modifier.
static const uint32_t DMABUF_FMTS[2] = { 0x34325258u, 0x34325241u };

static void dmabuf_send_feedback(Client* c, uint32_t id) {
    static uint8_t* table;
    if (!table) {
        uint8_t* t = (uint8_t*)PMM::AllocBytes(4096);
        if (!t) return;
        memset(t, 0, 4096);
        for (int i = 0; i < 4; i++) {        // 0, 1 linear; 2, 3 "no modifier"
            put32(t + i * 16, DMABUF_FMTS[i & 1]);
            if (i & 2) { put32(t + i * 16 + 8, 0xFFFFFFFFu); put32(t + i * 16 + 12, 0x00FFFFFFu); }
        }
        table = t;
    }
    uint8_t m[24];
    put32(m, id); put16(m + 4, 1); put16(m + 6, 12); put32(m + 8, 64);        // format_table(fd, size)
    tx_send_keymap(c, m, 12, (uint64_t)(uintptr_t)table, 64);
    put32(m, 8); put32(m + 4, (226u << 8) | GpuEnv::RenderMinor()); put32(m + 8, 0);           // dev_t of the render node
    send_event(c, id, 2, m, 12);                                              // main_device
    send_event(c, id, 4, m, 12);                                              // tranche_target_device
    put32(m, 0);
    send_event(c, id, 6, m, 4);                                               // tranche_flags
    int e = GpuEnv::ImplicitLayout() ? 2 : 0;       // mesa takes "no modifier" only when nothing else is offered
    put32(m, 4); put16(m + 4, (uint16_t)e); put16(m + 6, (uint16_t)(e + 1));
    send_event(c, id, 5, m, 8);                                               // tranche_formats
    send_event(c, id, 3, nullptr, 0);                                         // tranche_done
    send_event(c, id, 0, nullptr, 0);                                         // done
}

// a v3 client gets the same list as events at bind
static void dmabuf_bound(Client* c, uint32_t id, uint32_t version) {
    if (version >= 4) return;
    uint8_t m[12];
    for (uint32_t f : DMABUF_FMTS) {
        put32(m, f); put32(m + 4, 0); put32(m + 8, 0);
        send_event(c, id, 0, m, 4);
        if (version >= 3) send_event(c, id, 1, m, 12);
    }
}
