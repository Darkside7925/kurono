// kcastd: Kurono's screen-cast portal service (org.freedesktop.portal.Desktop).
// speaks xdg-desktop-portal ScreenCast v4 on the session bus, asks /dev/kcast
// (the kernel's picker), hands out the kernel stream handle over d-bus and never
// grants or carries pictures itself.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include "dbus_client.h"
#include "kdev.h"
#include "ui/kcast_proto.h"

#define MAX_SESSIONS 16
#define MAX_REQS 16
enum { S_IDLE = 0, S_PIDQ, S_ASKING, S_GRANTED };
struct Session {
    int in_use;
    char path[256];
    char sender[64];
    uint32_t types, cursor, multiple;
    int state;
    uint32_t ask_id;
    uint32_t w, h, stride;
    int kind;
    int start_req;
};
struct Req {
    int in_use;
    char path[256];
    char sender[64];
    int ses;
    uint32_t bus_serial;
    int closed;
};
static struct Session g_ses[MAX_SESSIONS];
static struct Req g_req[MAX_REQS];
static DbBus g_bus;
static uint32_t g_token_seq = 1;
static volatile sig_atomic_t g_quit = 0;

static void logmsg(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[kcastd] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}
static int str_eq(const char* a, const char* b) { return a && b && strcmp(a, b) == 0; }
static int starts_with(const char* s, const char* p) {
    return s && p && strncmp(s, p, strlen(p)) == 0;
}
static void sender_escape(const char* sender, char* out, int cap) {
    int n = 0;
    const char* p = sender && sender[0] == ':' ? sender + 1 : (sender ? sender : "");
    for (; *p && n < cap - 1; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_')) c = '_';
        out[n++] = c;
    }
    out[n] = 0;
}
static void gen_token(const char* prefix, char* out, int cap) {
    snprintf(out, (size_t)cap, "%s%u", prefix, g_token_seq++);
}
static struct Session* find_session_path(const char* path) {
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (g_ses[i].in_use && str_eq(g_ses[i].path, path)) return &g_ses[i];
    return NULL;
}
static int ses_index(struct Session* s) { return (int)(s - g_ses); }
static struct Req* find_req_path(const char* path) {
    for (int i = 0; i < MAX_REQS; i++)
        if (g_req[i].in_use && str_eq(g_req[i].path, path)) return &g_req[i];
    return NULL;
}
static struct Req* alloc_req(void) {
    for (int i = 0; i < MAX_REQS; i++) if (!g_req[i].in_use) {
        memset(&g_req[i], 0, sizeof(g_req[i]));
        g_req[i].in_use = 1; g_req[i].ses = -1; return &g_req[i];
    }
    return NULL;
}
static int req_index(struct Req* r) { return (int)(r - g_req); }
static struct Session* alloc_session(void) {
    for (int i = 0; i < MAX_SESSIONS; i++) if (!g_ses[i].in_use) {
        memset(&g_ses[i], 0, sizeof(g_ses[i]));
        g_ses[i].in_use = 1; g_ses[i].start_req = -1;
        g_ses[i].types = KCAST_SCREEN | KCAST_WINDOW;
        // firefox asks for no mode when the pointer as extra data (4) is not offered, and people who share want to
        // see the pointer: in the picture, unless the program says hidden.
        g_ses[i].cursor = KCAST_CURSOR_IN_PICTURE;
        return &g_ses[i];
    }
    return NULL;
}

static void sig_response(const char* dest, const char* reqpath, uint32_t resp) {
    DbBody w; bb_init(&w);
    bb_u32(&w, resp);
    int lp = bb_dict_open(&w);
    bb_dict_close(&w, lp);
    if (!w.over)
        db_signal(&g_bus, dest, reqpath, "org.freedesktop.portal.Request", "Response",
                  "ua{sv}", w.b, w.len);
}
static void sig_response_session(const char* dest, const char* reqpath, const char* session_path) {
    DbBody w; bb_init(&w);
    bb_u32(&w, 0);
    int lp = bb_dict_open(&w);
    bb_entry_str(&w, "session_handle", session_path);
    bb_dict_close(&w, lp);
    if (!w.over)
        db_signal(&g_bus, dest, reqpath, "org.freedesktop.portal.Request", "Response",
                  "ua{sv}", w.b, w.len);
}
static void sig_response_start(const char* dest, const char* reqpath, uint32_t node_id,
                               int kind, uint32_t w, uint32_t h) {
    DbBody b; bb_init(&b);
    bb_u32(&b, 0);
    int outer = bb_dict_open(&b);
    bb_dict_key(&b, "streams");
    bb_sig(&b, "a(ua{sv})");
    bb_align(&b, 4);
    int arrpos = b.len;
    bb_u32(&b, 0);
    bb_align(&b, 8);
    int arrstart = b.len;
    bb_align(&b, 8);
    bb_u32(&b, node_id);
    int opts = bb_dict_open(&b);
    bb_entry_u32(&b, "source_type", (uint32_t)kind);
    bb_dict_key(&b, "size");
    bb_sig(&b, "(ii)");
    bb_align(&b, 8);
    bb_i32(&b, (int32_t)w);
    bb_i32(&b, (int32_t)h);
    bb_dict_close(&b, opts);
    bb_patch_u32(&b, arrpos, (uint32_t)(b.len - arrstart));
    bb_dict_close(&b, outer);
    if (!b.over)
        db_signal(&g_bus, dest, reqpath, "org.freedesktop.portal.Request", "Response",
                  "ua{sv}", b.b, b.len);
}
static void sig_session_closed(const char* dest, const char* path) {
    db_signal(&g_bus, dest, path, "org.freedesktop.portal.Session", "Closed", "", NULL, 0);
}
static void drop_req(struct Session* s) {
    if (s->start_req >= 0 && s->start_req < MAX_REQS && g_req[s->start_req].in_use) {
        g_req[s->start_req].in_use = 0;
        s->start_req = -1;
    }
}
static void close_session(struct Session* s, int notify) {
    if (s->ask_id) {
        kdev_stop(s->ask_id);
        if (notify) sig_session_closed(s->sender, s->path);
    }
    drop_req(s);
    s->in_use = 0;
}

// ---- kcast events ----
static void handle_kcast_event(const struct KcastEvent* ev) {
    if (ev->type == KCAST_EV_ANSWER) {
        struct Session* s = NULL;
        for (int i = 0; i < MAX_SESSIONS; i++)
            if (g_ses[i].in_use && g_ses[i].ask_id == ev->id && g_ses[i].state == S_ASKING) s = &g_ses[i];
        if (!s) {
            if (ev->status == 0) kdev_stop(ev->id);
            return;
        }
        struct Req* r = (s->start_req >= 0 && s->start_req < MAX_REQS) ? &g_req[s->start_req] : NULL;
        int closed = !r || r->closed;
        if (ev->status != 0) {
            uint32_t resp = ev->status == 1 ? 1u : 2u;
            if (!closed) sig_response(r->sender, r->path, resp);
            if (r) r->in_use = 0;
            s->start_req = -1; s->ask_id = 0; s->state = S_IDLE;
            logmsg("ask %u %s", ev->id, ev->status == 1 ? "denied" : "timed out");
            return;
        }
        if (closed) {
            kdev_stop(ev->id);
            if (r) r->in_use = 0;
            s->start_req = -1; s->ask_id = 0; s->state = S_IDLE;
            return;
        }
        s->kind = (int)ev->kind;
        s->w = ev->w; s->h = ev->h; s->stride = ev->stride;
        s->state = S_GRANTED;
        sig_response_start(r->sender, r->path, ev->id, s->kind, s->w, s->h);
        r->in_use = 0;
        s->start_req = -1;
        logmsg("ask %u granted %ux%u kind=%u", ev->id, s->w, s->h, s->kind);
    } else if (ev->type == KCAST_EV_ENDED) {
        struct Session* s = NULL;
        for (int i = 0; i < MAX_SESSIONS; i++)
            if (g_ses[i].in_use && g_ses[i].ask_id == ev->id) s = &g_ses[i];
        if (!s) return;
        logmsg("stream %u ended", ev->id);
        sig_session_closed(s->sender, s->path);
        drop_req(s);
        s->in_use = 0;
    } else if (ev->type == KCAST_EV_SIZE) {
        struct Session* s = NULL;
        for (int i = 0; i < MAX_SESSIONS; i++)
            if (g_ses[i].in_use && g_ses[i].ask_id == ev->id) s = &g_ses[i];
        if (s) { s->w = ev->w; s->h = ev->h; s->stride = ev->stride; }
    }
}

// ---- bus handlers ----
static void parse_pid_reply(const DbMsg* m) {
    for (int ri = 0; ri < MAX_REQS; ri++) {
        struct Req* r = &g_req[ri];
        if (!r->in_use || r->bus_serial != m->reply_serial) continue;
        r->bus_serial = 0;
        if (r->ses < 0 || r->ses >= MAX_SESSIONS || !g_ses[r->ses].in_use) { r->in_use = 0; break; }
        struct Session* s = &g_ses[r->ses];
        if (r->closed) {
            r->in_use = 0; s->start_req = -1; s->state = S_IDLE;
            break;
        }
        uint32_t pid = 0;
        if (m->type == DB_MSG_RETURN) {
            int p = m->body_off;
            if (db_get_u32(m, &p, &pid) < 0) pid = 0;
        }
        if (pid == 0) {
            sig_response(r->sender, r->path, 2);
            r->in_use = 0; s->start_req = -1; s->state = S_IDLE;
            break;
        }
        uint32_t id = 0;
        uint32_t kinds = s->types ? s->types : (KCAST_SCREEN | KCAST_WINDOW);
        if (kdev_ask(pid, kinds, s->cursor, s->multiple, &id) < 0) {
            logmsg("kdev ask pid=%u failed: %s", pid, strerror(errno));
            sig_response(r->sender, r->path, 2);
            r->in_use = 0; s->start_req = -1; s->state = S_IDLE;
            break;
        }
        s->ask_id = id;
        s->state = S_ASKING;
        logmsg("ask %u for pid %u from %s", id, pid, s->sender);
        break;
    }
}

static void method_create_session(const DbMsg* call) {
    struct DbDict d;
    char handle[128] = "", stoken[128] = "";
    if (db_dict_begin(call, call->body_off, &d) == 0) {
        char key[64];
        while (db_dict_next(call, &d, key, sizeof(key))) {
            if (str_eq(key, "handle_token")) db_dict_get_str(call, &d, handle, sizeof(handle));
            else if (str_eq(key, "session_handle_token")) db_dict_get_str(call, &d, stoken, sizeof(stoken));
        }
    }
    if (!handle[0]) gen_token("kcast_r", handle, sizeof(handle));
    if (!stoken[0]) gen_token("kcast_s", stoken, sizeof(stoken));
    struct Session* s = alloc_session();
    if (!s) { db_error(&g_bus, call, "org.freedesktop.DBus.Error.LimitsExceeded", "too many sessions"); return; }
    char esc[64];
    sender_escape(call->sender, esc, sizeof(esc));
    snprintf(s->sender, sizeof(s->sender), "%s", call->sender);
    snprintf(s->path, sizeof(s->path), "/org/freedesktop/portal/desktop/session/%s/%s", esc, stoken);
    char reqpath[256];
    snprintf(reqpath, sizeof(reqpath), "/org/freedesktop/portal/desktop/request/%s/%s", esc, handle);
    DbBody w; bb_init(&w); bb_str(&w, reqpath);
    if (!w.over) db_reply(&g_bus, call, "o", w.b, w.len, NULL, 0);
    sig_response_session(call->sender, reqpath, s->path);
}

static int parse_handle_token(const DbMsg* call, int p, char* handle, int cap) {
    handle[0] = 0;
    struct DbDict d;
    if (db_dict_begin(call, p, &d) != 0) return 0;
    char key[64];
    while (db_dict_next(call, &d, key, sizeof(key)))
        if (str_eq(key, "handle_token")) db_dict_get_str(call, &d, handle, cap);
    return 1;
}

static void method_select_sources(const DbMsg* call) {
    int p = call->body_off;
    char sespath[256], handle[128];
    if (db_get_str(call, &p, sespath, sizeof(sespath)) < 0) {
        db_error(&g_bus, call, "org.freedesktop.DBus.Error.InvalidArgs", "Bad session handle");
        return;
    }
    struct Session* s = find_session_path(sespath);
    if (!s) { db_error(&g_bus, call, "org.freedesktop.DBus.Error.InvalidArgs", "Invalid session"); return; }
    struct DbDict d;
    handle[0] = 0;
    if (db_dict_begin(call, p, &d) == 0) {
        char key[64];
        while (db_dict_next(call, &d, key, sizeof(key))) {
            if (str_eq(key, "types")) {
                uint32_t v = 0; if (db_dict_get_u32(call, &d, &v) == 0) s->types = v;
            } else if (str_eq(key, "cursor_mode")) {
                uint32_t v = 0;
                if (db_dict_get_u32(call, &d, &v) == 0)
                    s->cursor = (v & KCAST_CURSOR_IN_PICTURE) ? KCAST_CURSOR_IN_PICTURE : KCAST_CURSOR_HIDDEN;
            } else if (str_eq(key, "multiple")) {
                uint32_t v = 0; if (db_dict_get_u32(call, &d, &v) == 0) s->multiple = v ? 1u : 0u;
            } else if (str_eq(key, "handle_token")) {
                db_dict_get_str(call, &d, handle, sizeof(handle));
            }
        }
    }
    if (!handle[0]) gen_token("kcast_r", handle, sizeof(handle));
    char esc[64], reqpath[256];
    sender_escape(call->sender, esc, sizeof(esc));
    snprintf(reqpath, sizeof(reqpath), "/org/freedesktop/portal/desktop/request/%s/%s", esc, handle);
    DbBody w; bb_init(&w); bb_str(&w, reqpath);
    if (!w.over) db_reply(&g_bus, call, "o", w.b, w.len, NULL, 0);
    sig_response(call->sender, reqpath, 0);
}

static void method_start(const DbMsg* call) {
    int p = call->body_off;
    char sespath[256], parent[128], handle[128];
    if (db_get_str(call, &p, sespath, sizeof(sespath)) < 0 ||
        db_get_str(call, &p, parent, sizeof(parent)) < 0) {
        db_error(&g_bus, call, "org.freedesktop.DBus.Error.InvalidArgs", "Bad arguments");
        return;
    }
    struct Session* s = find_session_path(sespath);
    if (!s) { db_error(&g_bus, call, "org.freedesktop.DBus.Error.InvalidArgs", "Invalid session"); return; }
    handle[0] = 0;
    parse_handle_token(call, p, handle, sizeof(handle));
    if (!handle[0]) gen_token("kcast_r", handle, sizeof(handle));
    if (s->ask_id) {
        kdev_stop(s->ask_id);
        s->ask_id = 0;
        drop_req(s);
        s->state = S_IDLE;
    }
    char esc[64], reqpath[256];
    sender_escape(call->sender, esc, sizeof(esc));
    snprintf(reqpath, sizeof(reqpath), "/org/freedesktop/portal/desktop/request/%s/%s", esc, handle);
    struct Req* r = alloc_req();
    if (!r) { db_error(&g_bus, call, "org.freedesktop.DBus.Error.LimitsExceeded", "too many requests"); return; }
    snprintf(r->path, sizeof(r->path), "%s", reqpath);
    snprintf(r->sender, sizeof(r->sender), "%s", call->sender);
    r->ses = ses_index(s);
    s->start_req = req_index(r);
    s->state = S_PIDQ;
    DbBody w; bb_init(&w); bb_str(&w, reqpath);
    if (!w.over) db_reply(&g_bus, call, "o", w.b, w.len, NULL, 0);
    DbBody q; bb_init(&q); bb_str(&q, s->sender);
    uint32_t serial = 0;
    if (db_call(&g_bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                "org.freedesktop.DBus", "GetConnectionUnixProcessID", "s",
                q.b, q.len, &serial) < 0) {
        sig_response(r->sender, r->path, 2);
        r->in_use = 0; s->start_req = -1; s->state = S_IDLE;
        return;
    }
    r->bus_serial = serial;
    logmsg("Start %s request %s", s->path, reqpath);
}

static void method_open_pw_remote(const DbMsg* call) {
    int p = call->body_off;
    char sespath[256];
    if (db_get_str(call, &p, sespath, sizeof(sespath)) < 0) {
        db_error(&g_bus, call, "org.freedesktop.DBus.Error.InvalidArgs", "Bad session handle");
        return;
    }
    struct Session* s = find_session_path(sespath);
    if (!s) { db_error(&g_bus, call, "org.freedesktop.DBus.Error.InvalidArgs", "Invalid session"); return; }
    if (s->state != S_GRANTED || s->ask_id == 0) {
        db_error(&g_bus, call, "org.freedesktop.DBus.Error.Failed", "No stream");
        return;
    }
    int fd = kdev_handle(s->ask_id);
    if (fd < 0) {
        db_error(&g_bus, call, "org.freedesktop.DBus.Error.Failed", strerror(-fd));
        return;
    }
    uint8_t body[4] = { 0, 0, 0, 0 };
    int r = db_reply(&g_bus, call, "h", body, 4, &fd, 1);
    close(fd);
    if (r < 0) logmsg("OpenPipeWireRemote fd reply failed");
}

static void method_properties(const DbMsg* call) {
    const char* m = call->member;
    int p = call->body_off;
    if (str_eq(m, "Get")) {
        char iface[128], prop[128];
        if (db_get_str(call, &p, iface, sizeof(iface)) < 0 ||
            db_get_str(call, &p, prop, sizeof(prop)) < 0) {
            db_error(&g_bus, call, "org.freedesktop.DBus.Error.InvalidArgs", "Expected interface and property");
            return;
        }
        uint32_t v = 0;
        if (!str_eq(iface, "org.freedesktop.portal.ScreenCast")) {
            db_error(&g_bus, call, "org.freedesktop.DBus.Error.UnknownProperty", "No such property");
            return;
        }
        if (str_eq(prop, "version")) v = 4;
        else if (str_eq(prop, "AvailableSourceTypes")) v = KCAST_SCREEN | KCAST_WINDOW;
        else if (str_eq(prop, "AvailableCursorModes")) v = KCAST_CURSOR_HIDDEN | KCAST_CURSOR_IN_PICTURE;
        else { db_error(&g_bus, call, "org.freedesktop.DBus.Error.UnknownProperty", "No such property"); return; }
        DbBody w; bb_init(&w); bb_sig(&w, "u"); bb_align(&w, 4); bb_u32(&w, v);
        if (!w.over) db_reply(&g_bus, call, "v", w.b, w.len, NULL, 0);
    } else if (str_eq(m, "GetAll")) {
        char iface[128];
        if (db_get_str(call, &p, iface, sizeof(iface)) < 0) iface[0] = 0;
        DbBody w; bb_init(&w);
        int lp = bb_dict_open(&w);
        if (!iface[0] || str_eq(iface, "org.freedesktop.portal.ScreenCast")) {
            bb_entry_u32(&w, "version", 4);
            bb_entry_u32(&w, "AvailableSourceTypes", KCAST_SCREEN | KCAST_WINDOW);
            bb_entry_u32(&w, "AvailableCursorModes", KCAST_CURSOR_HIDDEN | KCAST_CURSOR_IN_PICTURE);
        }
        bb_dict_close(&w, lp);
        if (!w.over) db_reply(&g_bus, call, "a{sv}", w.b, w.len, NULL, 0);
    } else if (str_eq(m, "Set")) {
        db_error(&g_bus, call, "org.freedesktop.DBus.Error.PropertyReadOnly", "Property is read-only");
    } else {
        db_error(&g_bus, call, "org.freedesktop.DBus.Error.UnknownMethod", "No such method");
    }
}

static const char kIntrospect[] =
    "<node><interface name=\"org.freedesktop.portal.ScreenCast\">"
    "<method name=\"CreateSession\"><arg type=\"a{sv}\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
    "<method name=\"SelectSources\"><arg type=\"o\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
    "<method name=\"Start\"><arg type=\"o\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
    "<method name=\"OpenPipeWireRemote\"><arg type=\"o\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"in\"/><arg type=\"h\" direction=\"out\"/></method>"
    "<property name=\"version\" type=\"u\" access=\"read\"/>"
    "<property name=\"AvailableSourceTypes\" type=\"u\" access=\"read\"/>"
    "<property name=\"AvailableCursorModes\" type=\"u\" access=\"read\"/>"
    "</interface>"
    "<interface name=\"org.freedesktop.portal.Request\"><method name=\"Close\"/><signal name=\"Response\"><arg type=\"u\"/><arg type=\"a{sv}\"/></signal></interface>"
    "<interface name=\"org.freedesktop.portal.Session\"><method name=\"Close\"/><signal name=\"Closed\"/></interface>"
    "</node>";

static void method_close(const DbMsg* call) {
    if (str_eq(call->iface, "org.freedesktop.portal.Session") ||
        starts_with(call->path, "/org/freedesktop/portal/desktop/session/")) {
        struct Session* s = find_session_path(call->path);
        if (s) close_session(s, 0);
        db_reply(&g_bus, call, "", NULL, 0, NULL, 0);
        return;
    }
    if (str_eq(call->iface, "org.freedesktop.portal.Request") ||
        starts_with(call->path, "/org/freedesktop/portal/desktop/request/")) {
        struct Req* r = find_req_path(call->path);
        if (r) {
            r->closed = 1;
            if (r->ses >= 0 && r->ses < MAX_SESSIONS && g_ses[r->ses].in_use) {
                struct Session* s = &g_ses[r->ses];
                if (s->state == S_PIDQ) {
                    s->start_req = -1; s->state = S_IDLE;
                    r->in_use = 0;
                } else if (s->state == S_ASKING) {
                    s->start_req = -1;
                } else if (s->state == S_GRANTED) {
                    kdev_stop(s->ask_id);
                    s->ask_id = 0; s->state = S_IDLE;
                    r->in_use = 0;
                }
            }
        }
        db_reply(&g_bus, call, "", NULL, 0, NULL, 0);
        return;
    }
    db_error(&g_bus, call, "org.freedesktop.DBus.Error.UnknownObject", "No such object");
}

static void on_bus_msg(DbBus* b, const DbMsg* m, void* user) {
    (void)b; (void)user;
    if (m->type == DB_MSG_RETURN || m->type == DB_MSG_ERROR) { parse_pid_reply(m); return; }
    if (m->type == DB_MSG_SIGNAL) {
        if (str_eq(m->member, "NameOwnerChanged") && str_eq(m->iface, "org.freedesktop.DBus")) {
            int p = m->body_off;
            char name[128], oldo[128], newo[128];
            if (db_get_str(m, &p, name, sizeof(name)) < 0 ||
                db_get_str(m, &p, oldo, sizeof(oldo)) < 0 ||
                db_get_str(m, &p, newo, sizeof(newo)) < 0) return;
            if (newo[0]) return;
            const char* gone = (name[0] == ':') ? name : oldo;
            if (!gone || gone[0] != ':') return;
            for (int i = 0; i < MAX_SESSIONS; i++) {
                if (g_ses[i].in_use && str_eq(g_ses[i].sender, gone)) {
                    logmsg("client %s gone: closing %s", gone, g_ses[i].path);
                    close_session(&g_ses[i], 0);
                }
            }
            for (int r = 0; r < MAX_REQS; r++)
                if (g_req[r].in_use && str_eq(g_req[r].sender, gone)) g_req[r].in_use = 0;
        }
        return;
    }
    if (m->type != DB_MSG_CALL) return;
    if (starts_with(m->path, "/org/freedesktop/portal/desktop")) {
        if (str_eq(m->iface, "org.freedesktop.portal.ScreenCast")) {
            if (str_eq(m->member, "CreateSession")) { method_create_session(m); return; }
            if (str_eq(m->member, "SelectSources")) { method_select_sources(m); return; }
            if (str_eq(m->member, "Start")) { method_start(m); return; }
            if (str_eq(m->member, "OpenPipeWireRemote")) { method_open_pw_remote(m); return; }
        }
        if (str_eq(m->iface, "org.freedesktop.DBus.Properties")) { method_properties(m); return; }
        if (str_eq(m->member, "Close") &&
            (str_eq(m->iface, "org.freedesktop.portal.Request") ||
             str_eq(m->iface, "org.freedesktop.portal.Session"))) { method_close(m); return; }
        if (str_eq(m->iface, "org.freedesktop.DBus.Introspectable") ||
            str_eq(m->iface, "org.freedesktop.DBus.Peer")) {
            if (str_eq(m->member, "Introspect")) {
                DbBody w; bb_init(&w); bb_str(&w, kIntrospect);
                if (!w.over) db_reply(&g_bus, m, "s", w.b, w.len, NULL, 0);
                return;
            }
            if (str_eq(m->member, "Ping")) { db_reply(&g_bus, m, "", NULL, 0, NULL, 0); return; }
            if (str_eq(m->member, "GetMachineId")) {
                DbBody w; bb_init(&w); bb_str(&w, "kurono");
                if (!w.over) db_reply(&g_bus, m, "s", w.b, w.len, NULL, 0);
                return;
            }
        }
        db_error(&g_bus, m, "org.freedesktop.DBus.Error.UnknownMethod", "No such method");
        return;
    }
    db_error(&g_bus, m, "org.freedesktop.DBus.Error.UnknownObject", "No such object");
}

static void on_term(int sig) { (void)sig; g_quit = 1; }

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    if (kdev_init() < 0) {
        fprintf(stderr, "[kcastd] cannot open kcast device\n");
        return 1;
    }
    const char* addr = getenv("DBUS_SESSION_BUS_ADDRESS");
    char err[160];
    if (db_connect(&g_bus, addr, err, sizeof(err)) < 0) {
        fprintf(stderr, "[kcastd] session bus: %s\n", err);
        return 1;
    }
    uint32_t code = 0;
    if (db_request_name(&g_bus, "org.freedesktop.portal.Desktop", 0, &code) < 0) {
        fprintf(stderr, "[kcastd] cannot own org.freedesktop.portal.Desktop\n");
        return 1;
    }
    db_add_match(&g_bus, "type='signal',interface='org.freedesktop.DBus',member='NameOwnerChanged'");
    g_bus.on_msg = on_bus_msg;
    g_bus.user = NULL;
    logmsg("started as %s fake=%d", g_bus.unique, kdev_poll_fd() < 0);
    while (!g_quit) {
        struct pollfd fds[2];
        int nf = 0;
        int ibus = nf;
        fds[nf].fd = g_bus.fd; fds[nf].events = POLLIN; fds[nf].revents = 0; nf++;
        int ik = -1;
        int kfd = kdev_poll_fd();
        if (kfd >= 0) {
            ik = nf;
            fds[nf].fd = kfd; fds[nf].events = POLLIN; fds[nf].revents = 0; nf++;
        }
        int r = poll(fds, (nfds_t)nf, kdev_poll_fd() < 0 ? 5 : 50);
        if (r < 0 && errno != EINTR) break;
        if (fds[ibus].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (db_poll_once(&g_bus, 0) < 0) { logmsg("bus connection lost"); break; }
        }
        db_dispatch_buffered(&g_bus);
        if (ik >= 0 && (fds[ik].revents & (POLLIN | POLLHUP | POLLERR))) {
            struct KcastEvent ev;
            int n;
            while ((n = kdev_read_event(&ev)) > 0) handle_kcast_event(&ev);
            if (n < 0) logmsg("kcast event read failed");
        }
        if (kdev_poll_fd() < 0) {
            struct KcastEvent ev;
            int n;
            while ((n = kdev_read_event(&ev)) > 0) handle_kcast_event(&ev);
        }
    }
    for (int i = 0; i < MAX_SESSIONS; i++) if (g_ses[i].in_use) close_session(&g_ses[i], 0);
    kdev_close();
    db_close(&g_bus);
    logmsg("exit");
    return 0;
}
