// kcast client: walks the ScreenCast portal sequence exactly like the browser's
// desktop capturer (CreateSession, SelectSources, Start, OpenPipeWireRemote, Close)
// and checks the response paths, stream node id and fd. also cancels requests and
// kills a client mid-session.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include "dbus_client.h"
#include "ui/kcast_proto.h"

struct Cli {
    DbBus bus;
    uint32_t wait_serial;
    int rep_done, rep_type, rep_len, rep_nfds;
    uint8_t rep_body[1024];
    int rep_fds[8];
    int sig_done, sig_resp;
    char expect_req[256];
    char sig_session[256];
    uint32_t sig_node;
    int sig_kind;
    int tokseq;
    char unique_esc[64];
};
static void esc(const char* s, char* out, int cap) {
    int n = 0; const char* p = (s && s[0] == ':') ? s + 1 : (s ? s : "");
    for (; *p && n < cap - 1; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_')) c = '_';
        out[n++] = c;
    }
    out[n] = 0;
}
static int streq(const char* a, const char* b) { return a && b && strcmp(a, b) == 0; }
static void req_path(struct Cli* c, char* out, int cap, const char* tok) {
    snprintf(out, (size_t)cap, "/org/freedesktop/portal/desktop/request/%s/%s", c->unique_esc, tok);
}
static void on_msg(DbBus* b, const DbMsg* m, void* user) {
    struct Cli* c = user;
    (void)b;
    if ((m->type == DB_MSG_RETURN || m->type == DB_MSG_ERROR) && m->reply_serial == c->wait_serial) {
        c->rep_done = 1; c->rep_type = m->type;
        c->rep_len = m->body_len > (int)sizeof(c->rep_body) ? (int)sizeof(c->rep_body) : m->body_len;
        memcpy(c->rep_body, m->raw + m->body_off, (size_t)c->rep_len);
        c->rep_nfds = m->nfds;
        for (int i = 0; i < m->nfds && i < 8; i++) c->rep_fds[i] = m->fds[i];
        return;
    }
    if (m->type == DB_MSG_SIGNAL && streq(m->member, "Response") && streq(m->path, c->expect_req)) {
        int p = m->body_off; uint32_t resp = 0;
        if (db_get_u32(m, &p, &resp) < 0) return;
        c->sig_resp = (int)resp;
        c->sig_session[0] = 0; c->sig_node = 0; c->sig_kind = 0;
        struct DbDict d;
        if (db_dict_begin(m, p, &d) == 0) {
            char key[64];
            while (db_dict_next(m, &d, key, sizeof(key))) {
                if (streq(key, "session_handle")) db_dict_get_str(m, &d, c->sig_session, sizeof(c->sig_session));
                else if (streq(key, "streams") && d.type[0] == 'a') {
                    int q = d.valp; q = (q + 3) & ~3;
                    int lim = m->body_off + m->body_len;
                    if (q + 4 <= lim) {
                        uint32_t blen = (uint32_t)m->raw[q] | ((uint32_t)m->raw[q+1] << 8) |
                                        ((uint32_t)m->raw[q+2] << 16) | ((uint32_t)m->raw[q+3] << 24);
                        q += 4; q = (q + 7) & ~7;
                        if (blen >= 8 && q + 8 <= lim) {
                            c->sig_node = (uint32_t)m->raw[q] | ((uint32_t)m->raw[q+1] << 8) |
                                          ((uint32_t)m->raw[q+2] << 16) | ((uint32_t)m->raw[q+3] << 24);
                            q += 4;
                            struct DbDict od;
                            if (db_dict_begin(m, q, &od) == 0) {
                                char k2[64];
                                while (db_dict_next(m, &od, k2, sizeof(k2))) {
                                    if (streq(k2, "source_type")) {
                                        uint32_t v = 0; db_dict_get_u32(m, &od, &v); c->sig_kind = (int)v;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        c->sig_done = 1;
    }
}
static int cli_open(struct Cli* c) {
    memset(c, 0, sizeof(*c));
    const char* addr = getenv("DBUS_SESSION_BUS_ADDRESS");
    char err[160];
    if (db_connect(&c->bus, addr, err, sizeof(err)) < 0) {
        fprintf(stderr, "[kcastcli] bus: %s\n", err); return -1;
    }
    c->bus.on_msg = on_msg; c->bus.user = c;
    esc(c->bus.unique, c->unique_esc, sizeof(c->unique_esc));
    db_add_match(&c->bus, "type='signal',interface='org.freedesktop.portal.Request',member='Response'");
    db_add_match(&c->bus, "type='signal',interface='org.freedesktop.portal.Session',member='Closed'");
    return 0;
}
static int cli_wait_reply(struct Cli* c, int timeout_ms) {
    for (int t = 0; t < timeout_ms; t += 10) {
        if (c->rep_done) return 0;
        if (db_poll_once(&c->bus, 10) < 0) return -1;
    }
    return -1;
}
static int cli_wait_sig(struct Cli* c, int timeout_ms) {
    for (int t = 0; t < timeout_ms; t += 10) {
        if (c->sig_done) return 0;
        if (db_poll_once(&c->bus, 10) < 0) return -1;
    }
    return -1;
}
static int cli_call(struct Cli* c, const char* dest, const char* path, const char* iface,
                    const char* member, const char* sig, const DbBody* body) {
    c->rep_done = 0; c->rep_type = 0; c->rep_len = 0; c->rep_nfds = 0;
    if (db_call(&c->bus, dest, path, iface, member, sig ? sig : "",
                body ? body->b : NULL, body ? body->len : 0, &c->wait_serial) < 0) return -1;
    if (cli_wait_reply(c, 10000) < 0) return -1;
    return c->rep_type == DB_MSG_RETURN ? 0 : -1;
}
static int wait_portal(struct Cli* c, int tries) {
    for (int i = 0; i < tries; i++) {
        DbBody q; bb_init(&q); bb_str(&q, "org.freedesktop.portal.Desktop");
        if (cli_call(c, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                     "GetNameOwner", "s", &q) == 0) return 0;
        usleep(50000);
    }
    return -1;
}
struct Flow { char sess[256]; char start_req[256]; uint32_t node; int kind; };
static int flow_start(struct Cli* c, struct Flow* f, int round) {
    char tok0[32], tok1[32], tok2[32], stok[32], rp[256];
    snprintf(tok0, sizeof(tok0), "r%dc", round);
    snprintf(tok1, sizeof(tok1), "r%ds", round);
    snprintf(tok2, sizeof(tok2), "r%dt", round);
    snprintf(stok, sizeof(stok), "r%dz", round);
    // CreateSession
    req_path(c, rp, sizeof(rp), tok0);
    snprintf(c->expect_req, sizeof(c->expect_req), "%s", rp);
    c->sig_done = 0;
    {
        DbBody w; bb_init(&w); int lp = bb_dict_open(&w);
        bb_entry_str(&w, "handle_token", tok0);
        bb_entry_str(&w, "session_handle_token", stok);
        bb_dict_close(&w, lp);
        if (cli_call(c, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                     "org.freedesktop.portal.ScreenCast", "CreateSession", "a{sv}", &w) < 0) {
            fprintf(stderr, "[kcastcli] FAIL CreateSession call r=%d\n", round); return -1;
        }
    }
    if (cli_wait_sig(c, 10000) < 0 || c->sig_resp != 0 || !c->sig_session[0]) {
        fprintf(stderr, "[kcastcli] FAIL CreateSession response r=%d resp=%d\n", round, c->sig_resp); return -1;
    }
    snprintf(f->sess, sizeof(f->sess), "%s", c->sig_session);
    // SelectSources
    req_path(c, rp, sizeof(rp), tok1);
    snprintf(c->expect_req, sizeof(c->expect_req), "%s", rp);
    c->sig_done = 0;
    {
        DbBody w; bb_init(&w); bb_str(&w, f->sess); int lp = bb_dict_open(&w);
        bb_entry_str(&w, "handle_token", tok1);
        bb_entry_u32(&w, "types", 3);
        bb_entry_u32(&w, "cursor_mode", 2);
        bb_dict_close(&w, lp);
        if (cli_call(c, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                     "org.freedesktop.portal.ScreenCast", "SelectSources", "oa{sv}", &w) < 0) {
            fprintf(stderr, "[kcastcli] FAIL SelectSources call r=%d\n", round); return -1;
        }
    }
    if (cli_wait_sig(c, 10000) < 0 || c->sig_resp != 0) {
        fprintf(stderr, "[kcastcli] FAIL SelectSources response r=%d resp=%d\n", round, c->sig_resp); return -1;
    }
    // Start
    req_path(c, rp, sizeof(rp), tok2);
    snprintf(f->start_req, sizeof(f->start_req), "%s", rp);
    snprintf(c->expect_req, sizeof(c->expect_req), "%s", rp);
    c->sig_done = 0;
    {
        DbBody w; bb_init(&w); bb_str(&w, f->sess); bb_str(&w, ""); int lp = bb_dict_open(&w);
        bb_entry_str(&w, "handle_token", tok2);
        bb_dict_close(&w, lp);
        if (cli_call(c, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                     "org.freedesktop.portal.ScreenCast", "Start", "osa{sv}", &w) < 0) {
            fprintf(stderr, "[kcastcli] FAIL Start call r=%d\n", round); return -1;
        }
    }
    if (cli_wait_sig(c, 15000) < 0 || c->sig_resp != 0 || !c->sig_node) {
        fprintf(stderr, "[kcastcli] FAIL Start response r=%d resp=%d node=%u\n", round, c->sig_resp, c->sig_node);
        return -1;
    }
    f->node = c->sig_node; f->kind = c->sig_kind;
    if (f->kind != KCAST_SCREEN && f->kind != KCAST_WINDOW) {
        fprintf(stderr, "[kcastcli] FAIL source_type=%d r=%d\n", f->kind, round); return -1;
    }
    return 0;
}
static int flow_close(struct Cli* c, struct Flow* f) {
    DbBody e; bb_init(&e);
    return cli_call(c, "org.freedesktop.portal.Desktop", f->sess,
                    "org.freedesktop.portal.Session", "Close", "", &e);
}
static int flow_open_fd(struct Cli* c, struct Flow* f) {
    DbBody w; bb_init(&w); bb_str(&w, f->sess); int lp = bb_dict_open(&w); bb_dict_close(&w, lp);
    if (cli_call(c, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                 "org.freedesktop.portal.ScreenCast", "OpenPipeWireRemote", "oa{sv}", &w) < 0) {
        fprintf(stderr, "[kcastcli] FAIL OpenPipeWireRemote call\n"); return -1;
    }
    if (c->rep_nfds < 1 || c->rep_fds[0] < 0) {
        fprintf(stderr, "[kcastcli] FAIL OpenPipeWireRemote no fd\n"); return -1;
    }
    int fd = c->rep_fds[0]; c->rep_fds[0] = -1;
    if (fcntl(fd, F_GETFD) < 0) {
        fprintf(stderr, "[kcastcli] FAIL fd invalid errno=%d\n", errno); close(fd); return -1;
    }
    struct KcastStart st;
    st.id = f->node;
    st.max_fps = 30;
    if (ioctl(fd, KCAST_IOC_START, &st) == 0) {
        int got = 0;
        for (int evs = 0; evs < 16 && !got; evs++) {
            struct pollfd pf = { fd, POLLIN, 0 };
            int pr = poll(&pf, 1, 3000);
            if (pr <= 0) {
                fprintf(stderr, "[kcastcli] FAIL no frame on stream handle node=%u pr=%d errno=%d\n", f->node, pr, errno);
                close(fd); return -1;
            }
            struct KcastEvent e;
            ssize_t n = read(fd, &e, sizeof(e));
            if (n != (ssize_t)sizeof(e)) {
                fprintf(stderr, "[kcastcli] FAIL handle event n=%ld node=%u\n", (long)n, f->node);
                close(fd); return -1;
            }
            if (e.type == KCAST_EV_SIZE && e.id == f->node && e.w && e.h) continue;
            if (e.type == KCAST_EV_FRAME && e.id == f->node) { got = 1; break; }
            fprintf(stderr, "[kcastcli] FAIL handle event type=%u id=%u node=%u\n", e.type, e.id, f->node);
            close(fd); return -1;
        }
        if (!got) {
            fprintf(stderr, "[kcastcli] FAIL no frame event node=%u\n", f->node);
            close(fd); return -1;
        }
    } else if (errno != ENOTTY) {
        fprintf(stderr, "[kcastcli] FAIL handle START errno=%d\n", errno);
        close(fd); return -1;
    }
    close(fd);
    return 0;
}
static int round_normal(struct Cli* c, int round) {
    struct Flow f;
    if (flow_start(c, &f, round) < 0) return -1;
    if (flow_open_fd(c, &f) < 0) { flow_close(c, &f); return -1; }
    if (flow_close(c, &f) < 0) {
        fprintf(stderr, "[kcastcli] FAIL Session.Close r=%d\n", round); return -1;
    }
    return 0;
}
static int round_cancel(struct Cli* c, int round) {
    struct Flow f;
    if (flow_start(c, &f, round) < 0) return -1;
    // close the request and the session while the stream is pending/open
    DbBody e; bb_init(&e);
    cli_call(c, "org.freedesktop.portal.Desktop", f.start_req,
             "org.freedesktop.portal.Request", "Close", "", &e);
    if (flow_close(c, &f) < 0) return -1;
    return 0;
}

int main(int argc, char** argv) {
    int rounds = 0, cancel = 0, killed = 0;
    const char* env = getenv("KCASTCLI_ROUNDS");
    if (env && *env) rounds = atoi(env);
    if (rounds <= 0) {
        int fd = open("/system/run/kcast/client_rounds", O_RDONLY);
        if (fd >= 0) {
            char b[32]; int n = (int)read(fd, b, sizeof(b) - 1); close(fd);
            if (n > 0) { b[n] = 0; rounds = atoi(b); }
        }
    }
    if (rounds <= 0 && argc > 1) rounds = atoi(argv[1]);
    if (rounds <= 0) rounds = 200;
    const char* ce = getenv("KCASTCLI_CANCEL"); if (ce && *ce) cancel = atoi(ce);
    if (cancel <= 0) cancel = 10;
    const char* ke = getenv("KCASTCLI_KILL"); if (ke && *ke) killed = atoi(ke);
    if (killed <= 0) killed = 5;
    struct Cli c;
    if (cli_open(&c) < 0) return 1;
    if (wait_portal(&c, 200) < 0) {
        fprintf(stderr, "[kcastcli] FAIL no portal service\n"); return 1;
    }
    fprintf(stderr, "[kcastcli] start rounds=%d cancel=%d killed=%d\n", rounds, cancel, killed);
    for (int i = 0; i < rounds; i++) {
        if (round_normal(&c, i) < 0) return 1;
        if ((i + 1) % 50 == 0) { fprintf(stderr, "[kcastcli] rounds %d\n", i + 1); }
    }
    for (int i = 0; i < cancel; i++) {
        if (round_cancel(&c, 100000 + i) < 0) return 1;
    }
    for (int i = 0; i < killed; i++) {
        int pfd[2];
        if (pipe(pfd) < 0) return 1;
        pid_t pid = fork();
        if (pid < 0) return 1;
        if (pid == 0) {
            close(pfd[0]);
            struct Cli ch;
            if (cli_open(&ch) < 0) _exit(2);
            if (wait_portal(&ch, 200) < 0) _exit(3);
            struct Flow f;
            if (flow_start(&ch, &f, 200000 + i) < 0) _exit(4);
            char ok = '1';
            if (write(pfd[1], &ok, 1) != 1) {}
            pause();
            _exit(0);
        }
        close(pfd[1]);
        char ok = 0;
        int n = (int)read(pfd[0], &ok, 1);
        close(pfd[0]);
        if (n != 1) {
            fprintf(stderr, "[kcastcli] FAIL killed child did not start\n");
            kill(pid, SIGKILL); waitpid(pid, NULL, 0); return 1;
        }
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        usleep(80000);
        if (round_normal(&c, 300000 + i) < 0) {
            fprintf(stderr, "[kcastcli] FAIL round after killed client\n"); return 1;
        }
    }
    // one last round checks that the service still answers after all the cancelled and killed ones.
    if (round_normal(&c, 999999) < 0) return 1;
    fprintf(stderr, "[kcastcli] PASS rounds=%d cancel=%d killed=%d\n", rounds, cancel, killed);
    db_close(&c.bus);
    return 0;
}
