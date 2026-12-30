#include "dbus_server.h"
#include "../system/limits.h"
#include "runtime_layout.h"   // the machine id
#include "systemd_compat.h"   // org.freedesktop.systemd1 / .login1 bridge
#include "../net/unix_socket.h"
#include "../drivers/serial.h"
#include "../fs/kvfs.h"
#include "../kernel/pmm.h"
#include "../ui/notification.h"   // Notify -> PostFrom with the app name

namespace {

// the session bus, in the kernel. on_connect / on_data run under the linux
// layer's global lock (UNIX_NEED_KLS), one at a time, so the tables and the
// static scratch buffers below need no lock of their own.

struct Client {
    bool in_use;
    int  sd;
    bool authed;                               // BEGIN seen, messages follow
    bool auth_ok;                              // OK sent
    bool wait_data;                            // DATA sent, waiting for the client's
    bool nul_seen;                             // the credentials byte
    bool dead;                                 // broke the protocol: closed once its handler is done
    char unique_name[16];                      // ":1.42"
    uint32_t serial;
    int      matches;                          // AddMatch count, > 0 gets broadcasts
    uint32_t skip;                             // bytes left of a message too big for rx
    uint8_t rx[16384];
    int rx_len;
    uint64_t total_in;                         // bytes received on this socket so far
    int npend;                                 // pending SCM_RIGHTS deliveries
    struct { UnixSocket::ControlMsg cm; uint64_t at; } pend[2];
};

struct NameEntry {
    bool in_use;
    bool allow_replace;
    char name[DBusServer::DBUS_NAME_LEN];
    int  owner_sd;
};

// 32 * ~16 kb of session-client records; allocated on the first connection, so
// a desktop with no dbus client carries none of it.
Client*   g_clients = nullptr;
NameEntry g_names[DBusServer::DBUS_MAX_NAMES];
int       g_listen_sd = -1;
int       g_next_unique = 1;

const char kBus[]    = "org.freedesktop.DBus";
const char kKernel[] = ":1.0";                 // owner of the in-kernel services
const char* const kKernelNames[] = {
    "org.freedesktop.Notifications", "org.freedesktop.systemd1",
    "org.freedesktop.login1", nullptr
};

enum { MSG_CALL = 1, MSG_RETURN = 2, MSG_ERROR = 3, MSG_SIGNAL = 4 };
enum { FLAG_NO_REPLY = 1 };
enum { F_PATH = 1, F_IFACE = 2, F_MEMBER = 3, F_ERROR = 4, F_REPLY = 5,
       F_DEST = 6, F_SENDER = 7, F_SIG = 8, F_FDS = 9 };

inline uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0]       | ((uint32_t)p[1] << 8) |
          ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline void put_le32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
inline int pad_to(int p, int align) { return (p + (align - 1)) & ~(align - 1); }

bool str_eq(const char* a, const char* b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == *b;
}
// does `s` start with `prefix`? it routes Properties calls on a systemd1 unit object path
// to the systemd-compat bridge.
bool str_eq_prefix(const char* s, const char* prefix) {
    while (*prefix) { if (*s != *prefix) return false; s++; prefix++; }
    return true;
}
int str_len(const char* s) { int n = 0; while (s[n]) n++; return n; }
void str_cpy(char* d, const char* s, int max) {
    int i; for (i = 0; i < max - 1 && s[i]; i++) d[i] = s[i];
    d[i] = 0;
}

Client* find_client(int sd) {
    if (!g_clients) return nullptr;
    for (int i = 0; i < DBusServer::DBUS_MAX_CLIENTS; i++) {
        if (g_clients[i].in_use && g_clients[i].sd == sd) return &g_clients[i];
    }
    return nullptr;
}

Client* alloc_client(int sd) {
    if (!g_clients) {
        g_clients = (Client*)PMM::AllocBytes(sizeof(Client) * DBusServer::DBUS_MAX_CLIENTS);
        if (!g_clients) return nullptr;
        memset(g_clients, 0, sizeof(Client) * DBusServer::DBUS_MAX_CLIENTS);
    }
    for (int i = 0; i < DBusServer::DBUS_MAX_CLIENTS; i++) {
        if (!g_clients[i].in_use) {
            Client* c = &g_clients[i];
            Limits::Used(Limits::DBUSCLIENTS, (uint32_t)i + 1);
            c->in_use = true;
            c->sd = sd;
            c->authed = c->auth_ok = c->wait_data = c->nul_seen = c->dead = false;
            c->serial = 1;
            c->matches = 0;
            c->skip = 0;
            c->rx_len = 0;
            c->total_in = 0;
            c->npend = 0;
            // unique name like ":1.<n>"
            int n = g_next_unique++;
            char r[12]; int ri = 0;
            while (n) { r[ri++] = (char)('0' + (n % 10)); n /= 10; }
            c->unique_name[0] = ':'; c->unique_name[1] = '1'; c->unique_name[2] = '.';
            int o = 3;
            while (ri && o < (int)sizeof(c->unique_name) - 1) c->unique_name[o++] = r[--ri];
            c->unique_name[o] = 0;
            return c;
        }
    }
    Limits::Full(Limits::DBUSCLIENTS);
    return nullptr;
}

// marshalling
// a bounded writer. alignment padding is always written as zero: libdbus treats
// a non-zero pad byte as a corrupt message and drops the connection. `over`
// sticks once something did not fit, and an overflowed message is never sent.
//
struct Writer {
    uint8_t* b; int cap; int p; bool over;
    Writer(uint8_t* buf, int c) : b(buf), cap(c), p(0), over(false) {}
    void u8(uint8_t v) { if (p < cap) b[p++] = v; else over = true; }
    void align(int a) { while ((p & (a - 1)) && !over) u8(0); }
    void u32(uint32_t v) {
        align(4);
        if (p + 4 > cap) { over = true; return; }
        put_le32(b + p, v); p += 4;
    }
    void bytes(const uint8_t* s, int n) {
        if (n < 0 || n > cap - p) { over = true; return; }
        for (int i = 0; i < n; i++) b[p++] = s[i];
    }
    void str(const char* s) {
        int n = str_len(s);
        u32((uint32_t)n); bytes((const uint8_t*)s, n); u8(0);
    }
    void sig(const char* s) {
        int n = str_len(s);
        u8((uint8_t)n); bytes((const uint8_t*)s, n); u8(0);
    }
};

// one message goes out in one piece or not at all: a short write would shift
// every byte after it. a client that stopped reading loses messages.
bool send_raw_cm(Client* c, const uint8_t* buf, int len, const UnixSocket::ControlMsg* cm) {
    if (!c->in_use || c->dead) return false;
    int pend = UnixSocket::PeerPendingBytes(c->sd);
    if (pend < 0) return false;                           // peer gone, reaped later
    if (pend + len + 1024 > UnixSocket::UNIX_RING_BYTES) {   // ring frames have headers too
        static int s_not_reading_logs = 0;
        if (s_not_reading_logs < 16) {
            s_not_reading_logs++;
            SerialLogger::Log("DBus: client not reading, message dropped sd=");
            SerialLogger::LogDec(c->sd);
            SerialLogger::Log("\r\n");
        }
        return false;
    }
    int w = cm ? UnixSocket::KernelInjectMsg(c->sd, buf, len, cm)
               : UnixSocket::KernelInject(c->sd, buf, len);
    if (w > 0 && w != len) c->dead = true;
    return w > 0;
}
void send_raw(Client* c, const uint8_t* buf, int len) { send_raw_cm(c, buf, len, nullptr); }

uint8_t g_out[24576];      // the message being built

void field_str(Writer& w, uint8_t code, char type, const char* v) {
    w.align(8);
    w.u8(code); w.u8(1); w.u8((uint8_t)type); w.u8(0);
    if (type == 'g') w.sig(v); else w.str(v);
}
void field_u32(Writer& w, uint8_t code, uint32_t v) {
    w.align(8);
    w.u8(code); w.u8(1); w.u8('u'); w.u8(0);
    w.u32(v);
}

// a message from the bus itself or an in-kernel service. null fields are left out.
void send_message(Client* c, uint8_t type, uint32_t reply_serial, const char* sender,
                  const char* path, const char* iface, const char* member,
                  const char* error, const char* sig, const uint8_t* body, int body_len) {
    Writer w(g_out, (int)sizeof(g_out));
    w.u8('l'); w.u8(type); w.u8(type == MSG_CALL ? 0 : FLAG_NO_REPLY); w.u8(1);
    w.u32((uint32_t)body_len);
    w.u32(c->serial++);
    int len_off = w.p;
    w.u32(0);
    int start = w.p;
    if (path)   field_str(w, F_PATH, 'o', path);
    if (iface)  field_str(w, F_IFACE, 's', iface);
    if (member) field_str(w, F_MEMBER, 's', member);
    if (error)  field_str(w, F_ERROR, 's', error);
    if (type == MSG_RETURN || type == MSG_ERROR) field_u32(w, F_REPLY, reply_serial);
    field_str(w, F_DEST, 's', c->unique_name);
    field_str(w, F_SENDER, 's', sender);
    if (sig && sig[0]) field_str(w, F_SIG, 'g', sig);
    if (!w.over) put_le32(g_out + len_off, (uint32_t)(w.p - start));
    w.align(8);
    w.bytes(body, body_len);
    if (!w.over) send_raw(c, g_out, w.p);
}

// parsing

struct ParsedMsg {
    uint8_t  type;
    uint8_t  flags;
    uint32_t serial;
    int  body_off;
    int  body_len;
    int  fields_end;                           // end of the header field array
    uint32_t fds;
    char path[128];
    char iface[256];
    char member[256];
    char dest[256];
};

// one header field at *p (8-aligned on entry): code, type, value offset. *p moves
// past it. every length comes from the client, so all of them are checked as
// unsigned against what is left before they are used.
bool next_field(const uint8_t* msg, int end, int* p, uint8_t* code, char* type,
                int* val, int* val_len) {
    int q = pad_to(*p, 8);
    if (q + 4 > end || msg[q + 1] != 1 || msg[q + 3] != 0) return false;
    *code = msg[q]; *type = (char)msg[q + 2];
    q += 4;                                    // 4-aligned here, strings need no pad
    uint32_t n;
    int hdr;
    switch (*type) {
        case 's': case 'o':
            if (q + 4 > end) return false;
            n = le32(msg + q); hdr = 4; break;
        case 'g':
            if (q + 1 > end) return false;
            n = msg[q]; hdr = 1; break;
        case 'u': case 'i': case 'b':
            if (q + 4 > end) return false;
            *val = q; *val_len = 4; *p = q + 4;
            return true;
        default:
            return false;                      // no defined field has another type
    }
    if (n >= (uint32_t)(end - q - hdr)) return false;   // room for the nul as well
    if (msg[q + hdr + (int)n] != 0) return false;
    *val = q + hdr; *val_len = (int)n;
    *p = q + hdr + (int)n + 1;
    return true;
}

// msg holds one whole message: on_data checked the two lengths against len.
bool parse_message(const uint8_t* msg, int len, ParsedMsg* out) {
    memset(out, 0, sizeof(*out));
    out->type     = msg[1];
    out->flags    = msg[2];
    out->body_len = (int)le32(msg + 4);
    out->serial   = le32(msg + 8);
    int end = 16 + (int)le32(msg + 12);
    out->fields_end = end;
    out->body_off   = pad_to(end, 8);
    if (out->serial == 0 || out->body_off + out->body_len != len) return false;
    int p = 16;
    while (p < end) {
        uint8_t code; char type; int v, n;
        if (!next_field(msg, end, &p, &code, &type, &v, &n)) return false;
        char* dst = nullptr; int cap = 0;
        if (type == 's' || type == 'o') {
            if (code == F_PATH)   { dst = out->path;   cap = (int)sizeof(out->path); }
            if (code == F_IFACE)  { dst = out->iface;  cap = (int)sizeof(out->iface); }
            if (code == F_MEMBER) { dst = out->member; cap = (int)sizeof(out->member); }
            if (code == F_DEST)   { dst = out->dest;   cap = (int)sizeof(out->dest); }
        }
        if (dst) {
            // names are at most 255 bytes by the spec; a longer path only matters
            // to its receiver, which gets the raw message.
            if (n >= cap && code != F_PATH) return false;
            if (n >= cap) n = cap - 1;
            for (int i = 0; i < n; i++) dst[i] = (char)msg[v + i];
            dst[n] = 0;
        }
        if (code == F_FDS && type == 'u') out->fds = le32(msg + v);
        p = pad_to(p, 8);
    }
    return true;
}

// read one 4-aligned dbus string from a message body; *p moves past its nul.
// bounded by `end` and by the caller's buffer.
bool body_string(const uint8_t* msg, int end, int* p, char* out, int cap, int* full = nullptr) {
    *p = pad_to(*p, 4);
    if (*p + 4 > end) return false;
    uint32_t sl = le32(msg + *p); *p += 4;
    if (sl > 65535u || *p + (int)sl + 1 > end) return false;
    int n = (int)sl;
    if (full) *full = n;
    if (n > cap - 1) n = cap - 1;
    for (int i = 0; i < n; i++) out[i] = (char)msg[*p + i];
    out[n] = 0;
    *p += (int)sl + 1;
    return true;
}

// replies

void reply(Client* c, const ParsedMsg& pm, const char* sender, const char* sig,
           const uint8_t* body, int body_len) {
    if (pm.flags & FLAG_NO_REPLY) return;
    send_message(c, MSG_RETURN, pm.serial, sender, nullptr, nullptr, nullptr, nullptr,
                 sig, body, body_len);
}
void reply_w(Client* c, const ParsedMsg& pm, const char* sender, const char* sig, const Writer& w) {
    if (!w.over) reply(c, pm, sender, sig, w.b, w.p);
}
void reply_str(Client* c, const ParsedMsg& pm, const char* sender, const char* s) {
    uint8_t b[512]; Writer w(b, (int)sizeof(b));
    w.str(s);
    reply_w(c, pm, sender, "s", w);
}
void reply_u32(Client* c, const ParsedMsg& pm, const char* sender, const char* sig, uint32_t v) {
    uint8_t b[4]; put_le32(b, v);
    reply(c, pm, sender, sig, b, 4);
}
void reply_error(Client* c, const ParsedMsg& pm, const char* name, const char* text) {
    if (pm.type != MSG_CALL || (pm.flags & FLAG_NO_REPLY)) return;
    uint8_t b[256]; Writer w(b, (int)sizeof(b));
    w.str(text);
    send_message(c, MSG_ERROR, pm.serial, kBus, nullptr, nullptr, nullptr, name, "s", b, w.p);
}

// names

bool is_kernel_name(const char* n) {
    for (int i = 0; kKernelNames[i]; i++) if (str_eq(kKernelNames[i], n)) return true;
    return false;
}
NameEntry* find_name(const char* n) {
    for (int i = 0; i < DBusServer::DBUS_MAX_NAMES; i++)
        if (g_names[i].in_use && str_eq(g_names[i].name, n)) return &g_names[i];
    return nullptr;
}
// the client behind a unique or well-known name, null if there is none.
Client* client_of(const char* n) {
    if (!g_clients) return nullptr;
    if (n[0] == ':') {
        for (int i = 0; i < DBusServer::DBUS_MAX_CLIENTS; i++) {
            Client* c = &g_clients[i];
            if (c->in_use && c->authed && !c->dead && str_eq(c->unique_name, n)) return c;
        }
        return nullptr;
    }
    NameEntry* e = find_name(n);
    return e ? find_client(e->owner_sd) : nullptr;
}
const char* owner_of(const char* n) {
    if (str_eq(n, kBus)) return kBus;
    if (str_eq(n, kKernel) || is_kernel_name(n)) return kKernel;
    Client* c = client_of(n);
    return c ? c->unique_name : nullptr;
}

void signal_name(Client* c, const char* member, const char* name) {
    uint8_t b[320]; Writer w(b, (int)sizeof(b));
    w.str(name);
    if (!w.over) send_message(c, MSG_SIGNAL, 0, kBus, "/org/freedesktop/DBus", kBus, member,
                              nullptr, "s", b, w.p);
}
void signal_owner_changed(const char* name, const char* from, const char* to) {
    uint8_t b[400]; Writer w(b, (int)sizeof(b));
    w.str(name); w.str(from); w.str(to);
    if (w.over || !g_clients) return;
    for (int i = 0; i < DBusServer::DBUS_MAX_CLIENTS; i++) {
        Client* c = &g_clients[i];
        if (c->in_use && c->authed && c->matches > 0)
            send_message(c, MSG_SIGNAL, 0, kBus, "/org/freedesktop/DBus", kBus,
                         "NameOwnerChanged", nullptr, "sss", b, w.p);
    }
}

// forget a client: its record, its names, the server end of its socket.
void drop_client(Client* c) {
    int sd = c->sd;
    bool was_on_bus = c->authed;
    char unique[sizeof(c->unique_name)];
    str_cpy(unique, c->unique_name, (int)sizeof(unique));
    for (int i = 0; i < c->npend; i++) UnixSocket::DropFiles(c->pend[i].cm);
    c->npend = 0;
    c->in_use = false;
    c->sd = -1;
    c->rx_len = 0;
    for (int k = 0; k < DBusServer::DBUS_MAX_NAMES; k++) {
        if (!g_names[k].in_use || g_names[k].owner_sd != sd) continue;
        g_names[k].in_use = false;
        signal_owner_changed(g_names[k].name, unique, "");
    }
    if (was_on_bus) signal_owner_changed(unique, unique, "");
    UnixSocket::Close(sd);
}

// a client that exited was never noticed (no close callback): its record, its
// bus names and the server end of its socket stayed taken, and after 32 runs of
// a dbus client the table was full. reap hung-up peers before each accept, and
// before each batch of messages so a name is free again once its owner died.
// `keep` is the one being served: it may have sent its last words.
void reap_dead_clients(int keep) {
    if (!g_clients) return;
    for (int i = 0; i < DBusServer::DBUS_MAX_CLIENTS; i++) {
        Client* c = &g_clients[i];
        if (c->in_use && c->sd != keep && (c->dead || UnixSocket::PeerClosed(c->sd)))
            drop_client(c);
    }
}

// routing between clients

uint8_t g_fwd[24576];

// the sender's message with a SENDER field the sender cannot forge. fields are
// 8-aligned structs, so each one can be copied as it is. returns the length or 0.
//
int build_forward(const Client* from, const uint8_t* msg, const ParsedMsg& pm) {
    Writer w(g_fwd, (int)sizeof(g_fwd));
    w.bytes(msg, 12);                          // endian, type, flags, version, body len, serial
    w.u32(0);
    int p = 16;
    while (p < pm.fields_end) {
        int at = pad_to(p, 8);
        uint8_t code; char type; int v, n;
        if (!next_field(msg, pm.fields_end, &p, &code, &type, &v, &n)) return 0;
        if (code != F_SENDER) { w.align(8); w.bytes(msg + at, p - at); }
        p = pad_to(p, 8);
    }
    field_str(w, F_SENDER, 's', from->unique_name);
    if (w.over) return 0;
    put_le32(g_fwd + 12, (uint32_t)(w.p - 16));
    w.align(8);
    w.bytes(msg + pm.body_off, pm.body_len);
    return w.over ? 0 : w.p;
}

// takes ownership of *fds (passing it to the target or releasing it)
void route(Client* c, const uint8_t* msg, const ParsedMsg& pm,
           UnixSocket::ControlMsg* fds) {
    Client* to = pm.dest[0] ? client_of(pm.dest) : nullptr;
    if (pm.dest[0] && !to) {
        if (fds) UnixSocket::DropFiles(*fds);
        reply_error(c, pm, "org.freedesktop.DBus.Error.ServiceUnknown",
                    "The name is not provided by any running service");
        return;
    }
    if (pm.fds && (!fds || fds->passed_fd_count <= 0)) {
        reply_error(c, pm, "org.freedesktop.DBus.Error.NotSupported",
                    "This message cannot be forwarded");
        return;
    }
    int n = build_forward(c, msg, pm);
    if (!n) {
        if (fds) UnixSocket::DropFiles(*fds);
        reply_error(c, pm, "org.freedesktop.DBus.Error.NotSupported",
                    "This message cannot be forwarded");
        return;
    }
    if (to) {
        bool ok = send_raw_cm(to, g_fwd, n, pm.fds ? fds : nullptr);
        if (!ok && fds) UnixSocket::DropFiles(*fds);
        return;
    }
    if (fds) UnixSocket::DropFiles(*fds);   // a broadcast carries no fds here
    // a broadcast signal. rules are not evaluated here: whoever has any gets it, and
    // every client library filters against its own rules again.
    for (int i = 0; i < DBusServer::DBUS_MAX_CLIENTS; i++) {
        Client* o = &g_clients[i];
        if (o->in_use && o->authed && o->matches > 0) send_raw(o, g_fwd, n);
    }
}

// org.freedesktop.DBus

void request_name(Client* c, const ParsedMsg& pm, const char* name, uint32_t flags) {
    enum { ALLOW = 1, REPLACE = 2 };
    enum { PRIMARY = 1, EXISTS = 3, ALREADY = 4 };
    NameEntry* e = find_name(name);
    if (str_eq(name, kBus) || is_kernel_name(name)) { reply_u32(c, pm, kBus, "u", EXISTS); return; }
    if (e && e->owner_sd == c->sd) {
        e->allow_replace = (flags & ALLOW) != 0;
        reply_u32(c, pm, kBus, "u", ALREADY);
        return;
    }
    const char* from = "";
    if (e) {
        // there is no waiting queue: a taken name is simply taken.
        if (!(flags & REPLACE) || !e->allow_replace) { reply_u32(c, pm, kBus, "u", EXISTS); return; }
        Client* old = find_client(e->owner_sd);
        if (old) { signal_name(old, "NameLost", name); from = old->unique_name; }
    } else {
        for (int i = 0; i < DBusServer::DBUS_MAX_NAMES && !e; i++)
            if (!g_names[i].in_use) e = &g_names[i];
        if (!e) {
            Limits::Full(Limits::DBUSNAMES);
            reply_error(c, pm, "org.freedesktop.DBus.Error.LimitsExceeded", "Too many names");
            return;
        }
        str_cpy(e->name, name, DBusServer::DBUS_NAME_LEN);
        e->in_use = true;
    }
    e->owner_sd = c->sd;
    e->allow_replace = (flags & ALLOW) != 0;
    signal_owner_changed(name, from, c->unique_name);
    signal_name(c, "NameAcquired", name);
    reply_u32(c, pm, kBus, "u", PRIMARY);
}

bool valid_bus_name(const char* n, int full) {
    if (n[0] == ':' || full <= 0 || full >= DBusServer::DBUS_NAME_LEN) return false;
    bool dot = false;
    for (int i = 0; n[i]; i++) {
        char ch = n[i];
        if (ch == '.') { dot = true; continue; }
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')) return false;
    }
    return dot;
}

void bus_call(Client* c, const uint8_t* msg, int len, const ParsedMsg& pm) {
    const char* m = pm.member;
    if (str_eq(pm.iface, "org.freedesktop.DBus.Peer")) {
        if (str_eq(m, "Ping")) { reply(c, pm, kBus, "", nullptr, 0); return; }
        if (str_eq(m, "GetMachineId")) { reply_str(c, pm, kBus, RuntimeLayout::MachineId()); return; }
    } else if (str_eq(pm.iface, "org.freedesktop.DBus.Introspectable")) {
        if (str_eq(m, "Introspect")) { reply_str(c, pm, kBus, "<node/>"); return; }
    } else if (str_eq(pm.iface, "org.freedesktop.DBus.Properties")) {
        if (str_eq(m, "GetAll")) {             // an empty a{sv}: length 0, padded to 8
            uint8_t b[8] = {0};
            reply(c, pm, kBus, "a{sv}", b, 8);
            return;
        }
    } else if (!pm.iface[0] || str_eq(pm.iface, kBus)) {
        // the interface is optional in a call.
        char name[256]; name[0] = 0;
        int p = pm.body_off, full = 0;
        bool has = body_string(msg, len, &p, name, (int)sizeof(name), &full) &&
                   full < (int)sizeof(name);
        if (str_eq(m, "Hello")) {
            reply_str(c, pm, kBus, c->unique_name);
            signal_name(c, "NameAcquired", c->unique_name);
            return;
        }
        if (str_eq(m, "GetId")) { reply_str(c, pm, kBus, RuntimeLayout::MachineId()); return; }
        if (str_eq(m, "ListNames") || str_eq(m, "ListActivatableNames")) {
            static uint8_t b[12288]; Writer w(b, (int)sizeof(b));
            w.u32(0);
            w.str(kBus);
            if (str_eq(m, "ListNames")) {
                w.str(kKernel);
                for (int i = 0; kKernelNames[i]; i++) w.str(kKernelNames[i]);
                for (int i = 0; i < DBusServer::DBUS_MAX_CLIENTS; i++)
                    if (g_clients[i].in_use && g_clients[i].authed) w.str(g_clients[i].unique_name);
                for (int i = 0; i < DBusServer::DBUS_MAX_NAMES; i++)
                    if (g_names[i].in_use) w.str(g_names[i].name);
            }
            put_le32(b, (uint32_t)(w.p - 4));
            reply_w(c, pm, kBus, "as", w);
            return;
        }
        if (str_eq(m, "UpdateActivationEnvironment") || str_eq(m, "ReloadConfig")) {
            reply(c, pm, kBus, "", nullptr, 0);
            return;
        }
        if (str_eq(m, "AddMatch")) {
            c->matches++;
            reply(c, pm, kBus, "", nullptr, 0);
            return;
        }
        if (str_eq(m, "RemoveMatch")) {
            if (c->matches > 0) c->matches--;
            reply(c, pm, kBus, "", nullptr, 0);
            return;
        }
        bool wants_name =
            str_eq(m, "RequestName") || str_eq(m, "ReleaseName") || str_eq(m, "GetNameOwner") ||
            str_eq(m, "NameHasOwner") || str_eq(m, "StartServiceByName") ||
            str_eq(m, "ListQueuedOwners") || str_eq(m, "GetConnectionUnixUser") ||
            str_eq(m, "GetConnectionUnixProcessID") || str_eq(m, "GetConnectionCredentials");
        if (wants_name && !has) {
            reply_error(c, pm, "org.freedesktop.DBus.Error.InvalidArgs", "Expected a bus name");
            return;
        }
        if (str_eq(m, "RequestName") || str_eq(m, "ReleaseName")) {
            if (!valid_bus_name(name, full)) {
                reply_error(c, pm, "org.freedesktop.DBus.Error.InvalidArgs", "Not a valid bus name");
                return;
            }
            if (str_eq(m, "RequestName")) {
                p = pad_to(p, 4);
                request_name(c, pm, name, p + 4 <= len ? le32(msg + p) : 0);
                return;
            }
            NameEntry* e = find_name(name);
            if (!e) { reply_u32(c, pm, kBus, "u", owner_of(name) ? 3 : 2); return; }  // not owner / no such name
            if (e->owner_sd != c->sd) { reply_u32(c, pm, kBus, "u", 3); return; }
            e->in_use = false;
            signal_owner_changed(name, c->unique_name, "");
            signal_name(c, "NameLost", name);
            reply_u32(c, pm, kBus, "u", 1);
            return;
        }
        const char* owner = wants_name ? owner_of(name) : nullptr;
        if (str_eq(m, "NameHasOwner")) { reply_u32(c, pm, kBus, "b", owner ? 1 : 0); return; }
        if (wants_name && !owner) {
            // nothing is started on demand here, so an unowned name is an unknown
            // service: apps then take the path they have without it.
            reply_error(c, pm, str_eq(m, "StartServiceByName")
                                   ? "org.freedesktop.DBus.Error.ServiceUnknown"
                                   : "org.freedesktop.DBus.Error.NameHasNoOwner",
                        "The name is not provided by any running service");
            return;
        }
        if (str_eq(m, "GetNameOwner")) { reply_str(c, pm, kBus, owner); return; }
        if (str_eq(m, "StartServiceByName")) { reply_u32(c, pm, kBus, "u", 2); return; }  // already running
        if (str_eq(m, "ListQueuedOwners")) {
            uint8_t b[64]; Writer w(b, (int)sizeof(b));
            w.u32(0); w.str(owner);
            put_le32(b, (uint32_t)(w.p - 4));
            reply_w(c, pm, kBus, "as", w);
            return;
        }
        if (wants_name) {
            UnixSocket::Credentials cr = {0, 0, 0, 0};
            Client* o = client_of(name);
            if (o) UnixSocket::GetPeerCred(o->sd, &cr);
            // a socket remembers the scheduler's pid, while programs and /dev/kcast know the linux
            // pid, so the share window maps the linux one.
            if (cr.lpid) cr.pid = cr.lpid;
            if (str_eq(m, "GetConnectionUnixUser"))      { reply_u32(c, pm, kBus, "u", cr.uid); return; }
            if (str_eq(m, "GetConnectionUnixProcessID")) { reply_u32(c, pm, kBus, "u", cr.pid); return; }
            uint8_t b[128]; Writer w(b, (int)sizeof(b));       // GetConnectionCredentials
            w.u32(0); w.align(8);
            int start = w.p;
            w.str("UnixUserID"); w.sig("u"); w.u32(cr.uid);
            w.align(8);
            w.str("ProcessID");  w.sig("u"); w.u32(cr.pid);
            put_le32(b, (uint32_t)(w.p - start));
            reply_w(c, pm, kBus, "a{sv}", w);
            return;
        }
    }
    reply_error(c, pm, "org.freedesktop.DBus.Error.UnknownMethod", "No such method on the bus");
}

// in-kernel services

void notifications_call(Client* c, const uint8_t* msg, int len, const ParsedMsg& pm) {
    if (str_eq(pm.member, "GetCapabilities")) {
        uint8_t b[256]; Writer w(b, (int)sizeof(b));
        w.u32(0);
        w.str("actions"); w.str("body"); w.str("body-markup"); w.str("icon-static");
        put_le32(b, (uint32_t)(w.p - 4));
        reply_w(c, pm, kKernel, "as", w);
    } else if (str_eq(pm.member, "GetServerInformation")) {
        // libnotify asks for this first and gives up without it.
        uint8_t b[128]; Writer w(b, (int)sizeof(b));
        w.str("Kurono"); w.str("Amanaric"); w.str("1"); w.str("1.2");
        reply_w(c, pm, kKernel, "ssss", w);
    } else if (str_eq(pm.member, "CloseNotification")) {
        reply(c, pm, kKernel, "", nullptr, 0);
    } else if (str_eq(pm.member, "Notify")) {
        // Notify(susssasa{sv}i): app_name, replaces_id, app_icon, summary,
        // body, ... Show the summary/body as a toast named after the app, and
        // keep it in the history. Always succeed - return a fresh notification
        // id.
        static uint32_t notif_id = 1;
        char app[64], icon_name[64], summary[192], text[512];
        app[0] = icon_name[0] = summary[0] = text[0] = 0;
        int p = pm.body_off;
        bool ok = body_string(msg, len, &p, app, (int)sizeof(app));
        if (ok) { p = pad_to(p, 4); if (p + 4 <= len) p += 4; }   // replaces_id
        if (ok) ok = body_string(msg, len, &p, icon_name, (int)sizeof(icon_name));
        if (ok) ok = body_string(msg, len, &p, summary, (int)sizeof(summary));
        if (ok) body_string(msg, len, &p, text, (int)sizeof(text));
        if (summary[0] || text[0])
            NotificationManager::PostFrom(app[0] ? app : nullptr, summary, text,
                                          NotificationManager::ICON_INFO, 4000);
        reply_u32(c, pm, kKernel, "u", notif_id++);
    } else {
        reply_error(c, pm, "org.freedesktop.DBus.Error.UnknownMethod", "No such method");
    }
}

// hand systemd and logind requests to the compatibility bridge, which answers unit
// queries and properties from the live service state. it returns a reply or -1 if it
// does not handle the method.
void systemd_call(Client* c, const uint8_t* msg, int len, const ParsedMsg& pm) {
    static uint8_t sd_body[8192];   // large enough for a full ListUnits
    memset(sd_body, 0, sizeof(sd_body));   // its padding is skipped over, not written
    const char* sig = "";
    int n = SystemdCompat::DBusDispatch(pm.iface, pm.member, pm.path, msg, len, pm.body_off,
                                        sd_body, (int)sizeof(sd_body), &sig);
    if (n >= 0) reply(c, pm, kKernel, sig, sd_body, n);
    else if (n == -2) reply_error(c, pm, "org.freedesktop.DBus.Error.Failed", "The unit could not be started or stopped");
    else reply_error(c, pm, "org.freedesktop.DBus.Error.UnknownMethod", "No such method");
}

void handle_message(Client* c, const uint8_t* msg, int len, uint64_t abs_start,
                    uint64_t abs_end) {
    ParsedMsg pm;
    if (!parse_message(msg, len, &pm)) {
        c->dead = true;                        // out of step or hostile
        return;
    }
    UnixSocket::ControlMsg fds;
    UnixSocket::ControlMsg* fdp = nullptr;
    if (pm.fds) {
        for (int i = 0; i < c->npend; i++) {
            if (c->pend[i].at >= abs_start && c->pend[i].at < abs_end) {
                fds = c->pend[i].cm;
                fdp = &fds;
                for (int k = i + 1; k < c->npend; k++) c->pend[k - 1] = c->pend[k];
                c->npend--;
                memset(&c->pend[c->npend].cm, 0, sizeof(c->pend[c->npend].cm));
                break;
            }
        }
    }
    if (pm.type != MSG_CALL) {
        // replies and errors go to their caller, signals to whoever listens.
        if (pm.type == MSG_SIGNAL || pm.dest[0]) route(c, msg, pm, fdp);
        else if (fdp) UnixSocket::DropFiles(fds);
        return;
    }
    if (pm.dest[0] && client_of(pm.dest)) { route(c, msg, pm, fdp); return; }
    if (fdp) UnixSocket::DropFiles(fds);

    bool to_kernel = !pm.dest[0] || str_eq(pm.dest, kKernel) || is_kernel_name(pm.dest);
    if (to_kernel && str_eq(pm.iface, "org.freedesktop.Notifications")) {
        notifications_call(c, msg, len, pm);
    } else if (to_kernel &&
               (str_eq(pm.iface, "org.freedesktop.systemd1.Manager") ||
                str_eq(pm.iface, "org.freedesktop.login1.Manager") ||
                str_eq(pm.iface, "org.freedesktop.systemd1.Unit") ||
                (str_eq(pm.iface, "org.freedesktop.DBus.Properties") &&
                 str_eq_prefix(pm.path, "/org/freedesktop/systemd1")))) {
        systemd_call(c, msg, len, pm);
    } else if (to_kernel || str_eq(pm.dest, kBus)) {
        bus_call(c, msg, len, pm);
    } else {
        reply_error(c, pm, "org.freedesktop.DBus.Error.ServiceUnknown",
                    "The name is not provided by any running service");
    }
}

// the byte stream

// after "WORD": the argument start, or -1 if the line does not begin with it.
int line_arg(const uint8_t* l, int n, const char* word) {
    int k = str_len(word);
    if (n < k) return -1;
    for (int i = 0; i < k; i++) if (l[i] != (uint8_t)word[i]) return -1;
    if (n > k && l[k] != ' ') return -1;
    while (k < n && l[k] == ' ') k++;
    return k;
}

// parse one sasl line. a bare auth must be rejected with the mechanism list, and auth
// external without an identity gets data. the socket already knows its peer, so the
// identity is not used, and fd passing is not offered.
void auth_line(Client* c, const uint8_t* l, int n) {
    const char* say = "ERROR\r\n";
    int a;
    if ((a = line_arg(l, n, "AUTH")) >= 0) {
        int id = line_arg(l + a, n - a, "EXTERNAL");
        c->auth_ok = c->wait_data = false;
        if (id < 0) say = "REJECTED EXTERNAL\r\n";
        else if (a + id >= n) { c->wait_data = true; say = "DATA\r\n"; }
        else c->auth_ok = true;
    } else if (line_arg(l, n, "DATA") >= 0) {
        if (c->wait_data) { c->wait_data = false; c->auth_ok = true; }
        else say = "REJECTED EXTERNAL\r\n";
    } else if (line_arg(l, n, "NEGOTIATE_UNIX_FD") >= 0) {
        // libdbus/gio ask before sending fds; agreeing lets the portal hand one out.
        const char* a = c->auth_ok ? "AGREE_UNIX_FD\r\n" : "ERROR\r\n";
        send_raw(c, (const uint8_t*)a, str_len(a));
        return;
    } else if (line_arg(l, n, "CANCEL") >= 0 || line_arg(l, n, "ERROR") >= 0) {
        c->auth_ok = c->wait_data = false;
        say = "REJECTED EXTERNAL\r\n";
    } else if (line_arg(l, n, "BEGIN") >= 0) {
        if (c->auth_ok) c->authed = true;
        else c->dead = true;
        return;
    } else {
        send_raw(c, (const uint8_t*)say, str_len(say));   // NEGOTIATE_UNIX_FD, unknown
        return;
    }
    if (c->auth_ok) {
        char ok[64];
        str_cpy(ok, "OK ", (int)sizeof(ok));
        str_cpy(ok + 3, RuntimeLayout::MachineId(), (int)sizeof(ok) - 3);
        str_cpy(ok + 3 + str_len(RuntimeLayout::MachineId()), "\r\n", 3);
        send_raw(c, (const uint8_t*)ok, str_len(ok));
    } else {
        send_raw(c, (const uint8_t*)say, str_len(say));
    }
}

void rx_drop(Client* c, int n) {
    int rem = c->rx_len - n;
    for (int i = 0; i < rem; i++) c->rx[i] = c->rx[n + i];
    c->rx_len = rem;
}

// use up everything complete in rx.
void process_rx(Client* c) {
    while (!c->authed && !c->dead) {
        if (!c->nul_seen) {                    // libdbus sends one byte 0 first.
            if (c->rx_len == 0) return;
            c->nul_seen = true;
            if (c->rx[0] == 0) rx_drop(c, 1);
        }
        int p = 0;
        while (p + 1 < c->rx_len && !(c->rx[p] == '\r' && c->rx[p + 1] == '\n')) p++;
        if (p + 1 >= c->rx_len) {
            if (c->rx_len == (int)sizeof(c->rx)) c->dead = true;   // no such line
            break;
        }
        auth_line(c, c->rx, p);
        rx_drop(c, p + 2);
    }

    int p = 0;
    while (!c->dead && c->authed && c->rx_len - p >= 16) {
        const uint8_t* m = c->rx + p;
        uint32_t blen = le32(m + 4), flen = le32(m + 12);
        // the spec's limits (128 mb message, 64 mb array) also keep the sum below from
        // wrapping; a huge length would otherwise go negative and pass.
        if (m[0] != 'l' || m[3] != 1 || blen > (1u << 27) || flen > (1u << 26)) {
            c->dead = true;
            break;
        }
        uint32_t total = ((16 + flen + 7) & ~7u) + blen;
        if (total > sizeof(c->rx)) {
            // too big to hold (a notification with a large picture): refuse it and
            // step over it, the connection stays usable.
            ParsedMsg pm;
            memset(&pm, 0, sizeof(pm));
            pm.type = m[1]; pm.flags = m[2]; pm.serial = le32(m + 8);
            reply_error(c, pm, "org.freedesktop.DBus.Error.LimitsExceeded", "Message too large");
            c->skip = total - (uint32_t)(c->rx_len - p);
            p = c->rx_len;
            break;
        }
        if ((uint32_t)(c->rx_len - p) < total) break;
        uint64_t abs_base = c->total_in - (uint64_t)c->rx_len;
        handle_message(c, m, (int)total, abs_base + (uint64_t)p,
                       abs_base + (uint64_t)p + (uint64_t)total);
        p += (int)total;
    }
    if (c->dead) c->rx_len = 0;
    else if (p > 0) rx_drop(c, p);
}

void on_data(int sd, const uint8_t* data, int len, void* user) {
    (void)user;
    reap_dead_clients(sd);
    Client* c = find_client(sd);
    if (!c) return;
    // fds attached to this stream write (SCM_RIGHTS): remember where they landed so
    // the message with the FDS header field can take them through the bus.
    {
        UnixSocket::ControlMsg cm;
        bool any = false;
        UnixSocket::ControlMsg all;
        memset(&all, 0, sizeof(all));
        while (UnixSocket::TakePendingControlKeep(sd, &cm)) {
            if (cm.passed_fd_count <= 0) continue;
            for (int k = 0; k < cm.passed_fd_count &&
                 all.passed_fd_count < UnixSocket::UNIX_MAX_PASSED_FD; k++) {
                int d = all.passed_fd_count++;
                all.passed_fds[d]       = cm.passed_fds[k];
                all.passed_sd[d]        = cm.passed_sd[k];
                all.passed_is_socket[d] = cm.passed_is_socket[k];
                all.passed_shm_base[d]  = cm.passed_shm_base[k];
                all.passed_shm_size[d]  = cm.passed_shm_size[k];
                all.passed_shm_slot[d]  = cm.passed_shm_slot[k];
                all.passed_shm_pin[d]   = cm.passed_shm_pin[k];
                all.passed_shm_ro[d]    = cm.passed_shm_ro[k];
                all.passed_dmabuf[d]    = cm.passed_dmabuf[k];
                all.passed_file[d]      = cm.passed_file[k];
            }
            any = true;
        }
        if (any) {
            if (c->npend >= 2) {
                for (int k = 0; k < c->npend; k++) c->pend[k] = c->pend[k];
                c->npend = 1;
            }
            c->pend[c->npend].cm = all;
            c->pend[c->npend].at = c->total_in;
            c->npend++;
        }
    }
    uint64_t chunk_at = c->total_in;
    (void)chunk_at;
    while (len > 0 && !c->dead) {
        if (c->skip) {
            int n = (uint32_t)len < c->skip ? len : (int)c->skip;
            c->skip -= (uint32_t)n; data += n; len -= n; c->total_in += (uint64_t)n;
            continue;
        }
        int n = (int)sizeof(c->rx) - c->rx_len;
        if (n > len) n = len;
        for (int i = 0; i < n; i++) c->rx[c->rx_len + i] = data[i];
        c->rx_len += n; data += n; len -= n;
        c->total_in += (uint64_t)n;
        process_rx(c);
    }
    if (c->dead) drop_client(c);
}

void on_connect(int server_sd, int new_sd, void* user) {
    (void)server_sd; (void)user;
    reap_dead_clients(-1);
    if (!alloc_client(new_sd)) {
        UnixSocket::Close(new_sd);
        return;
    }
    SerialLogger::Log("DBus: client connected sd=");
    SerialLogger::LogDec(new_sd);
    SerialLogger::Log("\r\n");
}

}  // namespace

namespace DBusServer {

void Init() {
    if (g_clients) for (int i = 0; i < DBUS_MAX_CLIENTS; i++) g_clients[i].in_use = false;
    for (int i = 0; i < DBUS_MAX_NAMES; i++)   g_names[i].in_use   = false;

    g_listen_sd = UnixSocket::Create(UnixSocket::UNIX_SOCK_STREAM);
    if (g_listen_sd < 0) return;
    if (UnixSocket::Bind(g_listen_sd, "/system/run/user/1000/bus") < 0) return;
    UnixSocket::Listen(g_listen_sd, 32);
    UnixSocket::RegisterServer(g_listen_sd, on_connect, on_data, nullptr);

    // Drop a session.conf so dbus-launch can verify the daemon.
    KVFS::WriteString("/system/etc/dbus-1/session.conf",
        "<!DOCTYPE busconfig PUBLIC \"-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN\""
        " \"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd\">\n"
        "<busconfig>\n"
        "  <type>session</type>\n"
        "  <listen>unix:path=/system/run/user/1000/bus</listen>\n"
        "  <auth>EXTERNAL</auth>\n"
        "  <policy context=\"default\">\n"
        "    <allow send_destination=\"*\"/>\n"
        "    <allow eavesdrop=\"true\"/>\n"
        "    <allow own=\"*\"/>\n"
        "  </policy>\n"
        "</busconfig>\n");
    KVFS::WriteString("/system/run/user/1000/bus.info",
        "kurono dbus session daemon v1\n"
        "auth: EXTERNAL\n"
        "interfaces: org.freedesktop.DBus, .Notifications, .systemd1, .login1\n");
    SerialLogger::Log("DBus: listening on /system/run/user/1000/bus\r\n");
}

int ListenSd() { return g_listen_sd; }
int ClientCount() {
    int n = 0;
    if (g_clients) for (int i = 0; i < DBUS_MAX_CLIENTS; i++) if (g_clients[i].in_use) n++;
    return n;
}
int RegisteredNameCount() {
    int n = 0;
    for (int i = 0; i < DBUS_MAX_NAMES; i++) if (g_names[i].in_use) n++;
    return n;
}

void EmitSignal(const char* path, const char* iface, const char* member) {
    if (!g_clients || !path || !iface || !member) return;
    for (int i = 0; i < DBUS_MAX_CLIENTS; i++) {
        Client* c = &g_clients[i];
        if (c->in_use && c->authed && c->matches > 0)
            send_message(c, MSG_SIGNAL, 0, kKernel, path, iface, member, nullptr, nullptr, nullptr, 0);
    }
}

}  // namespace DBusServer
