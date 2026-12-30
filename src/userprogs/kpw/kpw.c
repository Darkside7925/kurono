// kpw: our own small libpipewire-0.3.so.0. there is no pipewire daemon on kurono: the descriptor a program gets from
// the screen cast portal is a kernel handle for one granted stream (src/ui/kcast_proto.h), and this library turns it
// into the pw_core and pw_stream a program expects. pictures are handed out straight from the kernel's ring, never
// copied here. needs nothing but libc.
#define _GNU_SOURCE
#define PW_API_LOOP_IMPL SPA_EXPORT
#define PW_API_CORE_IMPL SPA_EXPORT
#define PW_API_REGISTRY_IMPL SPA_EXPORT
#define PW_API_PROPERTIES SPA_EXPORT
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <spa/buffer/meta.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/video/raw.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>
#include <spa/utils/result.h>
#include <pipewire/pipewire.h>
#include "../../ui/kcast_proto.h"

void kpw_missing(const char *name, int *said) __attribute__((visibility("hidden")));

#define KPW_VERSION "1.4.9"
#define NELEM(a) ((int)(sizeof(a) / sizeof((a)[0])))

// one line on stderr. KPW_DEBUG=1 also prints the steps of a stream.
static void say(const char *fmt, ...) {
    char b[400];
    va_list ap;
    va_start(ap, fmt);
    int n = snprintf(b, sizeof(b), "[kpw] ");
    n += vsnprintf(b + n, sizeof(b) - (size_t)n - 2, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(b) - 2) n = (int)sizeof(b) - 2;
    b[n++] = '\n';
    ssize_t r = write(2, b, (size_t)n);
    (void)r;
}
static int g_debug = -1;
static int debug_on(void) {
    if (g_debug < 0) { const char *e = getenv("KPW_DEBUG"); g_debug = e && *e && *e != '0'; }
    return g_debug;
}
#define dbg(...) do { if (debug_on()) say(__VA_ARGS__); } while (0)

// a function we do not have: said once, answered with an error.
void kpw_missing(const char *name, int *said) {
    if (!__atomic_exchange_n(said, 1, __ATOMIC_RELAXED)) say("%s is not supported", name);
    errno = ENOTSUP;
}

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

// ---- loop: epoll, with the four spa interfaces a pw_loop is made of ----

struct lsrc {                       // a source made by loop utils; add_source callers bring their own spa_source
    struct spa_source s;
    struct kloop *l;
    int kind;                       // 1 io, 2 idle, 3 event, 4 timer, 5 signal
    bool close_fd, on;
    union {
        spa_source_io_func_t io;
        spa_source_idle_func_t idle;
        spa_source_event_func_t event;
        spa_source_timer_func_t timer;
        spa_source_signal_func_t sig;
    } f;
    int signo;
    struct lsrc *next;
};
struct inv {                        // one queued invoke
    spa_invoke_func_t fn;
    uint32_t seq;
    void *data;
    size_t size;
    void *user;
    int res;
    bool block, done;
    struct inv *next;
};
struct disp { struct epoll_event ev[32]; int n; struct disp *up; };   // what is being dispatched right now
struct kloop {
    struct pw_loop pub;
    struct spa_loop loop;
    struct spa_loop_control control;
    struct spa_loop_utils utils;
    struct spa_hook_list hooks;
    char name[32];
    int ep;
    pthread_t thread;
    int entered;
    struct disp *disp;
    struct lsrc *srcs;
    pthread_mutex_t qlock;
    pthread_cond_t qdone;
    struct inv *qhead, **qtail;
    struct spa_source *wake;
};

static uint32_t io_to_ep(uint32_t m) {
    return (m & SPA_IO_IN ? EPOLLIN : 0) | (m & SPA_IO_OUT ? EPOLLOUT : 0);
}
static int l_add_source(void *o, struct spa_source *s) {
    struct kloop *l = o;
    s->loop = &l->loop;
    s->priv = NULL;
    s->rmask = 0;
    struct epoll_event e = {.events = io_to_ep(s->mask), .data.ptr = s};
    return epoll_ctl(l->ep, EPOLL_CTL_ADD, s->fd, &e) < 0 ? -errno : 0;
}
static int l_update_source(void *o, struct spa_source *s) {
    struct kloop *l = o;
    struct epoll_event e = {.events = io_to_ep(s->mask), .data.ptr = s};
    return epoll_ctl(l->ep, EPOLL_CTL_MOD, s->fd, &e) < 0 ? -errno : 0;
}
static int l_remove_source(void *o, struct spa_source *s) {
    struct kloop *l = o;
    // a source can go away from inside another source's callback: forget it in the running round too
    for (struct disp *d = l->disp; d; d = d->up)
        for (int i = 0; i < d->n; i++)
            if (d->ev[i].data.ptr == s) d->ev[i].data.ptr = NULL;
    s->loop = NULL;
    return epoll_ctl(l->ep, EPOLL_CTL_DEL, s->fd, NULL) < 0 ? -errno : 0;
}
static bool in_loop(struct kloop *l) {
    return !l->entered || pthread_equal(l->thread, pthread_self());
}
static void run_queue(void *data, uint64_t count) {
    struct kloop *l = data;
    (void)count;
    for (;;) {
        pthread_mutex_lock(&l->qlock);
        struct inv *i = l->qhead;
        if (i && !(l->qhead = i->next)) l->qtail = &l->qhead;
        pthread_mutex_unlock(&l->qlock);
        if (!i) return;
        int res = i->fn(&l->loop, true, i->seq, i->size ? i->data : NULL, i->size, i->user);
        if (!i->block) { free(i); continue; }
        pthread_mutex_lock(&l->qlock);
        i->res = res;
        i->done = true;
        pthread_cond_broadcast(&l->qdone);
        pthread_mutex_unlock(&l->qlock);
    }
}
static int l_invoke(void *o, spa_invoke_func_t fn, uint32_t seq, const void *data, size_t size, bool block, void *user) {
    struct kloop *l = o;
    if (in_loop(l)) {
        run_queue(l, 0);
        return fn ? fn(&l->loop, false, seq, data, size, user) : 0;
    }
    if (!fn) return 0;
    struct inv *i = calloc(1, sizeof(*i) + size);
    if (!i) return -ENOMEM;
    i->fn = fn; i->seq = seq; i->size = size; i->user = user; i->block = block;
    i->data = i + 1;
    if (size) memcpy(i->data, data, size);
    pthread_mutex_lock(&l->qlock);
    *l->qtail = i;
    l->qtail = &i->next;
    pthread_mutex_unlock(&l->qlock);
    spa_loop_utils_signal_event(&l->utils, l->wake);
    if (!block) return seq != SPA_ID_INVALID ? SPA_RESULT_RETURN_ASYNC(seq) : 0;
    spa_loop_control_hook_before(&l->hooks);       // the loop's lock is let go while we wait
    pthread_mutex_lock(&l->qlock);
    while (!i->done) pthread_cond_wait(&l->qdone, &l->qlock);
    pthread_mutex_unlock(&l->qlock);
    spa_loop_control_hook_after(&l->hooks);
    int res = i->res;
    free(i);
    return res;
}
static const struct spa_loop_methods loop_methods = {
    SPA_VERSION_LOOP_METHODS,
    .add_source = l_add_source, .update_source = l_update_source, .remove_source = l_remove_source, .invoke = l_invoke,
};

static int l_get_fd(void *o) { return ((struct kloop *)o)->ep; }
static void l_add_hook(void *o, struct spa_hook *h, const struct spa_loop_control_hooks *hooks, void *data) {
    spa_hook_list_append(&((struct kloop *)o)->hooks, h, hooks, data);
}
static void l_enter(void *o) {
    struct kloop *l = o;
    l->thread = pthread_self();
    l->entered++;
}
static void l_leave(void *o) {
    struct kloop *l = o;
    if (l->entered > 0) l->entered--;
}
static int l_check(void *o) { return in_loop(o) ? 1 : 0; }
static int l_iterate(void *o, int timeout) {
    struct kloop *l = o;
    struct disp d = {.n = 0};
    spa_loop_control_hook_before(&l->hooks);
    int n = epoll_wait(l->ep, d.ev, NELEM(d.ev), timeout);
    int e = errno;
    spa_loop_control_hook_after(&l->hooks);
    if (n < 0) return -e;
    d.n = n;
    d.up = l->disp;
    l->disp = &d;
    for (int i = 0; i < n; i++) {
        struct spa_source *s = d.ev[i].data.ptr;
        if (!s) continue;
        uint32_t ev = d.ev[i].events;
        s->rmask = (ev & EPOLLIN ? SPA_IO_IN : 0) | (ev & EPOLLOUT ? SPA_IO_OUT : 0) |
                   (ev & EPOLLERR ? SPA_IO_ERR : 0) | (ev & EPOLLHUP ? SPA_IO_HUP : 0);
        if (s->func) s->func(s);
    }
    l->disp = d.up;
    return n;
}
static const struct spa_loop_control_methods control_methods = {
    SPA_VERSION_LOOP_CONTROL_METHODS,
    .get_fd = l_get_fd, .add_hook = l_add_hook, .enter = l_enter, .leave = l_leave, .iterate = l_iterate, .check = l_check,
};

static void src_fire(struct spa_source *s) {
    struct lsrc *x = SPA_CONTAINER_OF(s, struct lsrc, s);
    uint64_t v = 0;
    ssize_t r;
    switch (x->kind) {
    case 1: x->f.io(s->data, s->fd, s->rmask); break;
    case 2: x->f.idle(s->data); break;
    case 3:
        r = read(s->fd, &v, sizeof(v));
        if (r == (ssize_t)sizeof(v)) x->f.event(s->data, v);
        break;
    case 4:
        r = read(s->fd, &v, sizeof(v));
        if (r == (ssize_t)sizeof(v)) x->f.timer(s->data, v);
        break;
    case 5: {
        struct signalfd_siginfo si;
        r = read(s->fd, &si, sizeof(si));
        if (r == (ssize_t)sizeof(si)) x->f.sig(s->data, x->signo);
        break;
    }
    }
}
static struct lsrc *src_new(struct kloop *l, int kind, int fd, uint32_t mask, bool close_fd, void *data) {
    if (fd < 0) return NULL;
    struct lsrc *x = calloc(1, sizeof(*x));
    if (!x) { if (close_fd) close(fd); errno = ENOMEM; return NULL; }
    x->l = l;
    x->kind = kind;
    x->close_fd = close_fd;
    x->s.func = src_fire;
    x->s.data = data;
    x->s.fd = fd;
    x->s.mask = mask;
    int r = l_add_source(l, &x->s);
    if (r < 0) { if (close_fd) close(fd); free(x); errno = -r; return NULL; }
    x->next = l->srcs;
    l->srcs = x;
    return x;
}
static struct spa_source *u_add_io(void *o, int fd, uint32_t mask, bool cl, spa_source_io_func_t fn, void *data) {
    struct lsrc *x = src_new(o, 1, fd, mask, cl, data);
    if (!x) return NULL;
    x->f.io = fn;
    return &x->s;
}
static int u_update_io(void *o, struct spa_source *s, uint32_t mask) {
    s->mask = mask;
    return l_update_source(o, s);
}
static int u_enable_idle(void *o, struct spa_source *s, bool on) {
    struct lsrc *x = SPA_CONTAINER_OF(s, struct lsrc, s);
    uint64_t v = 1;
    (void)o;
    ssize_t r = 0;
    if (on && !x->on) r = write(s->fd, &v, sizeof(v));
    else if (!on && x->on) r = read(s->fd, &v, sizeof(v));
    (void)r;
    x->on = on;
    return 0;
}
static struct spa_source *u_add_idle(void *o, bool on, spa_source_idle_func_t fn, void *data) {
    struct lsrc *x = src_new(o, 2, eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK), SPA_IO_IN, true, data);
    if (!x) return NULL;
    x->f.idle = fn;
    if (on) u_enable_idle(o, &x->s, true);
    return &x->s;
}
static struct spa_source *u_add_event(void *o, spa_source_event_func_t fn, void *data) {
    struct lsrc *x = src_new(o, 3, eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK), SPA_IO_IN, true, data);
    if (!x) return NULL;
    x->f.event = fn;
    return &x->s;
}
static int u_signal_event(void *o, struct spa_source *s) {
    uint64_t v = 1;
    (void)o;
    if (!s) return -EINVAL;
    return write(s->fd, &v, sizeof(v)) == (ssize_t)sizeof(v) ? 0 : -errno;
}
static struct spa_source *u_add_timer(void *o, spa_source_timer_func_t fn, void *data) {
    struct lsrc *x = src_new(o, 4, timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK), SPA_IO_IN, true, data);
    if (!x) return NULL;
    x->f.timer = fn;
    return &x->s;
}
static int u_update_timer(void *o, struct spa_source *s, struct timespec *value, struct timespec *interval, bool absolute) {
    struct itimerspec it;
    (void)o;
    memset(&it, 0, sizeof(it));
    if (value) it.it_value = *value;
    else if (interval) { it.it_value = *interval; absolute = true; }
    if (interval) it.it_interval = *interval;
    return timerfd_settime(s->fd, absolute ? TFD_TIMER_ABSTIME : 0, &it, NULL) < 0 ? -errno : 0;
}
static struct spa_source *u_add_signal(void *o, int sig, spa_source_signal_func_t fn, void *data) {
    sigset_t m;
    sigemptyset(&m);
    sigaddset(&m, sig);
    struct lsrc *x = src_new(o, 5, signalfd(-1, &m, SFD_CLOEXEC | SFD_NONBLOCK), SPA_IO_IN, true, data);
    if (!x) return NULL;
    pthread_sigmask(SIG_BLOCK, &m, NULL);
    x->f.sig = fn;
    x->signo = sig;
    return &x->s;
}
static void u_destroy_source(void *o, struct spa_source *s) {
    struct kloop *l = o;
    if (!s) return;
    struct lsrc *x = SPA_CONTAINER_OF(s, struct lsrc, s);
    for (struct lsrc **p = &l->srcs; *p; p = &(*p)->next)
        if (*p == x) { *p = x->next; break; }
    if (s->loop) l_remove_source(l, s);
    if (x->close_fd && s->fd >= 0) close(s->fd);
    free(x);
}
static const struct spa_loop_utils_methods utils_methods = {
    SPA_VERSION_LOOP_UTILS_METHODS,
    .add_io = u_add_io, .update_io = u_update_io, .add_idle = u_add_idle, .enable_idle = u_enable_idle,
    .add_event = u_add_event, .signal_event = u_signal_event, .add_timer = u_add_timer, .update_timer = u_update_timer,
    .add_signal = u_add_signal, .destroy_source = u_destroy_source,
};

SPA_EXPORT int pw_loop_set_name(struct pw_loop *loop, const char *name) {
    struct kloop *l = SPA_CONTAINER_OF(loop, struct kloop, pub);
    snprintf(l->name, sizeof(l->name), "%s", name ? name : "loop");
    l->pub.name = l->name;
    return 0;
}
SPA_EXPORT struct pw_loop *pw_loop_new(const struct spa_dict *props) {
    (void)props;
    struct kloop *l = calloc(1, sizeof(*l));
    if (!l) return NULL;
    l->ep = epoll_create1(EPOLL_CLOEXEC);
    if (l->ep < 0) { int e = errno; free(l); errno = e; return NULL; }
    spa_hook_list_init(&l->hooks);
    pthread_mutex_init(&l->qlock, NULL);
    pthread_cond_init(&l->qdone, NULL);
    l->qtail = &l->qhead;
    l->loop.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_Loop, SPA_VERSION_LOOP, &loop_methods, l);
    l->control.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_LoopControl, SPA_VERSION_LOOP_CONTROL, &control_methods, l);
    l->utils.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_LoopUtils, SPA_VERSION_LOOP_UTILS, &utils_methods, l);
    l->pub.loop = &l->loop;
    l->pub.control = &l->control;
    l->pub.utils = &l->utils;
    pw_loop_set_name(&l->pub, NULL);
    l->wake = u_add_event(l, run_queue, l);
    if (!l->wake) { int e = errno; close(l->ep); free(l); errno = e; return NULL; }
    return &l->pub;
}
SPA_EXPORT void pw_loop_destroy(struct pw_loop *loop) {
    if (!loop) return;
    struct kloop *l = SPA_CONTAINER_OF(loop, struct kloop, pub);
    run_queue(l, 0);
    while (l->srcs) u_destroy_source(l, &l->srcs->s);
    close(l->ep);
    pthread_mutex_destroy(&l->qlock);
    pthread_cond_destroy(&l->qdone);
    free(l);
}

// ---- thread loop ----

// the lock counts by itself, so waiting lets go of it completely however often it was taken.
struct pw_thread_loop {
    struct pw_loop *loop;
    bool own_loop;
    pthread_mutex_t m;
    pthread_cond_t cond, accept;
    pthread_t owner;
    int depth;
    int n_wait, n_accept;
    pthread_t thread;
    bool started, running;
    struct spa_source *stop;
    struct spa_hook hook;
    struct spa_hook_list listeners;
};
static bool tl_mine(struct pw_thread_loop *t) {
    return __atomic_load_n(&t->depth, __ATOMIC_ACQUIRE) > 0 &&
           pthread_equal(__atomic_load_n(&t->owner, __ATOMIC_RELAXED), pthread_self());
}
static void tl_lock(struct pw_thread_loop *t) {
    if (tl_mine(t)) { t->depth++; return; }
    pthread_mutex_lock(&t->m);
    __atomic_store_n(&t->owner, pthread_self(), __ATOMIC_RELAXED);
    __atomic_store_n(&t->depth, 1, __ATOMIC_RELEASE);
}
static void tl_unlock(struct pw_thread_loop *t) {
    if (!tl_mine(t)) return;
    if (t->depth > 1) { t->depth--; return; }
    __atomic_store_n(&t->depth, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&t->m);
}
static int tl_wait(struct pw_thread_loop *t, pthread_cond_t *c, const struct timespec *until) {
    // libwebrtc waits once without holding the lock when it shuts a stream down. the real library answers that at
    // once (the mutex refuses), and blocking here would hang the program for good.
    if (!tl_mine(t)) return EPERM;
    int d = t->depth;
    __atomic_store_n(&t->depth, 0, __ATOMIC_RELEASE);
    int r = until ? pthread_cond_timedwait(c, &t->m, until) : pthread_cond_wait(c, &t->m);
    __atomic_store_n(&t->owner, pthread_self(), __ATOMIC_RELAXED);
    __atomic_store_n(&t->depth, d, __ATOMIC_RELEASE);
    return r;
}
static void tl_before(void *d) { tl_unlock(d); }
static void tl_after(void *d) { tl_lock(d); }
static const struct spa_loop_control_hooks tl_hooks = {SPA_VERSION_LOOP_CONTROL_HOOKS, .before = tl_before, .after = tl_after};
static void tl_stop_event(void *d, uint64_t n) { (void)n; ((struct pw_thread_loop *)d)->running = false; }
static void *tl_main(void *d) {
    struct pw_thread_loop *t = d;
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    pthread_setname_np(pthread_self(), "kpw");
    tl_lock(t);
    spa_loop_control_enter(t->loop->control);
    while (t->running) {
        int r = spa_loop_control_iterate(t->loop->control, -1);
        if (r < 0 && r != -EINTR) { say("loop error %d", r); break; }
    }
    spa_loop_control_leave(t->loop->control);
    tl_unlock(t);
    return NULL;
}
SPA_EXPORT struct pw_thread_loop *pw_thread_loop_new_full(struct pw_loop *loop, const char *name, const struct spa_dict *props) {
    struct pw_thread_loop *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    if (!loop) { loop = pw_loop_new(props); t->own_loop = true; }
    if (!loop) { free(t); return NULL; }
    t->loop = loop;
    pw_loop_set_name(loop, name ? name : "thread-loop");
    pthread_mutex_init(&t->m, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_REALTIME);
    pthread_cond_init(&t->cond, &ca);
    pthread_cond_init(&t->accept, &ca);
    pthread_condattr_destroy(&ca);
    spa_hook_list_init(&t->listeners);
    t->stop = spa_loop_utils_add_event(loop->utils, tl_stop_event, t);
    spa_loop_control_add_hook(loop->control, &t->hook, &tl_hooks, t);
    if (!t->stop) { pw_thread_loop_destroy(t); errno = ENOMEM; return NULL; }
    return t;
}
SPA_EXPORT struct pw_thread_loop *pw_thread_loop_new(const char *name, const struct spa_dict *props) {
    return pw_thread_loop_new_full(NULL, name, props);
}
SPA_EXPORT void pw_thread_loop_add_listener(struct pw_thread_loop *t, struct spa_hook *l,
                                            const struct pw_thread_loop_events *ev, void *data) {
    spa_hook_list_append(&t->listeners, l, ev, data);
}
SPA_EXPORT int pw_thread_loop_start(struct pw_thread_loop *t) {
    if (t->started) return 0;
    t->running = true;
    int e = pthread_create(&t->thread, NULL, tl_main, t);
    if (e) { t->running = false; return -e; }
    t->started = true;
    return 0;
}
SPA_EXPORT void pw_thread_loop_stop(struct pw_thread_loop *t) {
    if (!t || !t->started) return;
    spa_loop_utils_signal_event(t->loop->utils, t->stop);
    int d = 0;
    if (tl_mine(t)) {               // stopping with the lock held would wait for ourselves
        d = t->depth;
        t->depth = 1;
        tl_unlock(t);
    }
    pthread_join(t->thread, NULL);
    t->started = false;
    t->running = false;
    if (d) { tl_lock(t); t->depth = d; }
}
SPA_EXPORT void pw_thread_loop_destroy(struct pw_thread_loop *t) {
    if (!t) return;
    pw_thread_loop_stop(t);
    spa_hook_list_call_simple(&t->listeners, struct pw_thread_loop_events, destroy, 0);
    if (t->stop) spa_loop_utils_destroy_source(t->loop->utils, t->stop);
    if (t->hook.link.next) spa_hook_remove(&t->hook);
    spa_hook_list_clean(&t->listeners);
    if (t->own_loop) pw_loop_destroy(t->loop);
    pthread_mutex_destroy(&t->m);
    pthread_cond_destroy(&t->cond);
    pthread_cond_destroy(&t->accept);
    free(t);
}
SPA_EXPORT void pw_thread_loop_lock(struct pw_thread_loop *t) { tl_lock(t); }
SPA_EXPORT void pw_thread_loop_unlock(struct pw_thread_loop *t) { tl_unlock(t); }
SPA_EXPORT struct pw_loop *pw_thread_loop_get_loop(struct pw_thread_loop *t) { return t ? t->loop : NULL; }
SPA_EXPORT void pw_thread_loop_signal(struct pw_thread_loop *t, bool wait_for_accept) {
    if (t->n_wait > 0) pthread_cond_broadcast(&t->cond);
    if (!wait_for_accept) return;
    t->n_accept++;
    while (t->n_accept > 0)
        if (tl_wait(t, &t->accept, NULL)) break;
}
SPA_EXPORT void pw_thread_loop_wait(struct pw_thread_loop *t) {
    t->n_wait++;
    tl_wait(t, &t->cond, NULL);
    t->n_wait--;
}
SPA_EXPORT int pw_thread_loop_get_time(struct pw_thread_loop *t, struct timespec *at, int64_t timeout) {
    (void)t;
    if (clock_gettime(CLOCK_REALTIME, at) < 0) return -errno;
    at->tv_sec += timeout / 1000000000ll;
    at->tv_nsec += timeout % 1000000000ll;
    if (at->tv_nsec >= 1000000000l) { at->tv_sec++; at->tv_nsec -= 1000000000l; }
    return 0;
}
SPA_EXPORT int pw_thread_loop_timed_wait_full(struct pw_thread_loop *t, const struct timespec *at) {
    t->n_wait++;
    int r = tl_wait(t, &t->cond, at);
    t->n_wait--;
    return -r;
}
SPA_EXPORT int pw_thread_loop_timed_wait(struct pw_thread_loop *t, int sec) {
    struct timespec at;
    pw_thread_loop_get_time(t, &at, (int64_t)sec * 1000000000ll);
    return -pw_thread_loop_timed_wait_full(t, &at);
}
SPA_EXPORT void pw_thread_loop_accept(struct pw_thread_loop *t) {
    t->n_accept--;
    pthread_cond_broadcast(&t->accept);
}
SPA_EXPORT bool pw_thread_loop_in_thread(struct pw_thread_loop *t) {
    return t->started && pthread_equal(t->thread, pthread_self());
}

// ---- main loop, for programs that have no thread of their own for it ----

struct pw_main_loop { struct pw_loop *loop; volatile bool running; struct spa_hook_list listeners; struct spa_source *quit; };
static void ml_quit(void *d, uint64_t n) { (void)n; ((struct pw_main_loop *)d)->running = false; }
SPA_EXPORT struct pw_main_loop *pw_main_loop_new(const struct spa_dict *props) {
    struct pw_main_loop *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->loop = pw_loop_new(props);
    if (!m->loop) { free(m); return NULL; }
    spa_hook_list_init(&m->listeners);
    m->quit = spa_loop_utils_add_event(m->loop->utils, ml_quit, m);
    return m;
}
SPA_EXPORT void pw_main_loop_add_listener(struct pw_main_loop *m, struct spa_hook *l, const struct pw_main_loop_events *e, void *d) {
    spa_hook_list_append(&m->listeners, l, e, d);
}
SPA_EXPORT struct pw_loop *pw_main_loop_get_loop(struct pw_main_loop *m) { return m->loop; }
SPA_EXPORT void pw_main_loop_destroy(struct pw_main_loop *m) {
    if (!m) return;
    spa_hook_list_call_simple(&m->listeners, struct pw_main_loop_events, destroy, 0);
    spa_hook_list_clean(&m->listeners);
    pw_loop_destroy(m->loop);
    free(m);
}
SPA_EXPORT int pw_main_loop_quit(struct pw_main_loop *m) { return spa_loop_utils_signal_event(m->loop->utils, m->quit); }
SPA_EXPORT int pw_main_loop_run(struct pw_main_loop *m) {
    m->running = true;
    spa_loop_control_enter(m->loop->control);
    int r = 0;
    while (m->running) {
        r = spa_loop_control_iterate(m->loop->control, -1);
        if (r == -EINTR) r = 0;
        if (r < 0) break;
        r = 0;
    }
    spa_loop_control_leave(m->loop->control);
    return r;
}

// ---- properties ----

struct props { struct pw_properties pub; uint32_t cap; };
#define PROPS(p) SPA_CONTAINER_OF(p, struct props, pub)
static struct spa_dict_item *prop_items(const struct pw_properties *p) { return (struct spa_dict_item *)p->dict.items; }
SPA_EXPORT int pw_properties_set(struct pw_properties *p, const char *key, const char *value) {
    if (!p || !key || !*key) return 0;
    struct spa_dict_item *it = prop_items(p);
    uint32_t i;
    for (i = 0; i < p->dict.n_items; i++)
        if (!strcmp(it[i].key, key)) break;
    if (i < p->dict.n_items) {
        if (value && it[i].value && !strcmp(it[i].value, value)) return 0;
        if (!value) {
            free((char *)it[i].key);
            free((char *)it[i].value);
            it[i] = it[--p->dict.n_items];
            return 1;
        }
        char *v = strdup(value);
        if (!v) return -errno;
        free((char *)it[i].value);
        it[i].value = v;
        return 1;
    }
    if (!value) return 0;
    struct props *x = PROPS(p);
    if (p->dict.n_items == x->cap) {
        uint32_t nc = x->cap ? x->cap * 2 : 8;
        struct spa_dict_item *n = realloc(it, nc * sizeof(*n));
        if (!n) return -errno;
        p->dict.items = n;
        x->cap = nc;
        it = n;
    }
    char *k = strdup(key), *v = strdup(value);
    if (!k || !v) { free(k); free(v); return -ENOMEM; }
    it[p->dict.n_items++] = SPA_DICT_ITEM_INIT(k, v);
    return 1;
}
SPA_EXPORT struct pw_properties *pw_properties_new_dict(const struct spa_dict *d) {
    struct props *x = calloc(1, sizeof(*x));
    if (!x) return NULL;
    for (uint32_t i = 0; d && i < d->n_items; i++) pw_properties_set(&x->pub, d->items[i].key, d->items[i].value);
    return &x->pub;
}
SPA_EXPORT struct pw_properties *pw_properties_new(const char *key, ...) {
    struct pw_properties *p = pw_properties_new_dict(NULL);
    va_list ap;
    va_start(ap, key);
    while (p && key) {
        const char *v = va_arg(ap, const char *);
        pw_properties_set(p, key, v);
        key = va_arg(ap, const char *);
    }
    va_end(ap);
    return p;
}
// "key=value key=value", also with { } , : and quotes, which is as much of the relaxed json as a flat list needs.
static int prop_token(const char **s, const char *stop, char *out, size_t cap) {
    const char *p = *s;
    size_t n = 0;
    if (*p == '"') {
        for (p++; *p && *p != '"'; p++) {
            if (*p == '\\' && p[1]) p++;
            if (n + 1 < cap) out[n++] = *p;
        }
        if (*p == '"') p++;
    } else {
        for (; *p && !strchr(stop, *p); p++)
            if (n + 1 < cap) out[n++] = *p;
    }
    out[n] = 0;
    *s = p;
    return (int)n;
}
SPA_EXPORT int pw_properties_update_string(struct pw_properties *p, const char *str, size_t size) {
    char *copy = strndup(str ? str : "", size), k[256], v[1024];
    if (!copy) return -errno;
    const char *s = copy;
    int n = 0;
    for (;;) {
        s += strspn(s, " \t\r\n,{}");
        if (!*s) break;
        const char *was = s;
        prop_token(&s, " \t\r\n=:,{}", k, sizeof(k));
        s += strspn(s, " \t\r\n=:");
        prop_token(&s, " \t\r\n,{}", v, sizeof(v));
        if (k[0] && pw_properties_set(p, k, v) > 0) n++;
        if (s == was) s++;
    }
    free(copy);
    return n;
}
SPA_EXPORT struct pw_properties *pw_properties_new_string(const char *str) {
    struct pw_properties *p = pw_properties_new_dict(NULL);
    if (p && str) pw_properties_update_string(p, str, strlen(str));
    return p;
}
SPA_EXPORT struct pw_properties *pw_properties_copy(const struct pw_properties *p) { return pw_properties_new_dict(p ? &p->dict : NULL); }
SPA_EXPORT void pw_properties_clear(struct pw_properties *p) {
    struct spa_dict_item *it = prop_items(p);
    for (uint32_t i = 0; i < p->dict.n_items; i++) { free((char *)it[i].key); free((char *)it[i].value); }
    p->dict.n_items = 0;
}
SPA_EXPORT void pw_properties_free(struct pw_properties *p) {
    if (!p) return;
    pw_properties_clear(p);
    free((void *)p->dict.items);
    free(PROPS(p));
}
SPA_EXPORT int pw_properties_update(struct pw_properties *p, const struct spa_dict *d) {
    int n = 0;
    for (uint32_t i = 0; d && i < d->n_items; i++) n += pw_properties_set(p, d->items[i].key, d->items[i].value) > 0;
    return n;
}
SPA_EXPORT int pw_properties_add(struct pw_properties *p, const struct spa_dict *d) {
    int n = 0;
    for (uint32_t i = 0; d && i < d->n_items; i++)
        if (!spa_dict_lookup(&p->dict, d->items[i].key)) n += pw_properties_set(p, d->items[i].key, d->items[i].value) > 0;
    return n;
}
SPA_EXPORT int pw_properties_setva(struct pw_properties *p, const char *key, const char *fmt, va_list ap) {
    char *v = NULL;
    if (!fmt) return pw_properties_set(p, key, NULL);
    if (vasprintf(&v, fmt, ap) < 0) return -errno;
    int r = pw_properties_set(p, key, v);
    free(v);
    return r;
}
SPA_EXPORT int pw_properties_setf(struct pw_properties *p, const char *key, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = pw_properties_setva(p, key, fmt, ap);
    va_end(ap);
    return r;
}
SPA_EXPORT const char *pw_properties_get(const struct pw_properties *p, const char *key) { return p ? spa_dict_lookup(&p->dict, key) : NULL; }
SPA_EXPORT const char *pw_properties_iterate(const struct pw_properties *p, void **state) {
    uint32_t i = (uint32_t)(uintptr_t)*state;
    if (i >= p->dict.n_items) return NULL;
    *state = (void *)(uintptr_t)(i + 1);
    return p->dict.items[i].key;
}

// ---- library ----

SPA_EXPORT void pw_init(int *argc, char **argv[]) { (void)argc; (void)argv; dbg("init, version " KPW_VERSION); }
SPA_EXPORT void pw_deinit(void) {}
SPA_EXPORT const char *pw_get_library_version(void) { return KPW_VERSION; }
SPA_EXPORT bool pw_check_library_version(int major, int minor, int micro) {
    return major == 1 && (minor < 4 || (minor == 4 && micro <= 9));
}
SPA_EXPORT const char *pw_get_prgname(void) { return program_invocation_short_name; }
SPA_EXPORT const char *pw_get_application_name(void) { return program_invocation_short_name; }
SPA_EXPORT const char *pw_get_client_name(void) { return program_invocation_short_name; }
SPA_EXPORT const char *pw_direction_as_string(enum pw_direction d) { return d == PW_DIRECTION_INPUT ? "input" : "output"; }
SPA_EXPORT enum spa_log_level pw_log_level = SPA_LOG_LEVEL_NONE;
static struct spa_log_topic no_topic = {SPA_VERSION_LOG_TOPIC, "default", SPA_LOG_LEVEL_NONE, true};
SPA_EXPORT struct spa_log_topic *const PW_LOG_TOPIC_DEFAULT = &no_topic;
SPA_EXPORT void pw_log_set_level(enum spa_log_level level) { (void)level; }
SPA_EXPORT void pw_log_log(enum spa_log_level l, const char *f, int n, const char *fn, const char *fmt, ...) { (void)l; (void)f; (void)n; (void)fn; (void)fmt; }
SPA_EXPORT void pw_log_logt(enum spa_log_level l, const struct spa_log_topic *t, const char *f, int n, const char *fn, const char *fmt, ...) { (void)l; (void)t; (void)f; (void)n; (void)fn; (void)fmt; }

// ---- context, core, registry ----

struct pw_context { struct pw_loop *loop; struct pw_properties *props; void *user; struct pw_core *cores; };
// core and registry begin with a spa_interface: programs call their methods through it.
struct pw_proxy { struct spa_interface iface; int kind; struct pw_core *core; struct spa_hook_list ev, pev; void *user; struct pw_proxy *next; };
enum { K_CORE = 1, K_REGISTRY = 2 };
struct sync_req { uint32_t id; int seq; struct sync_req *next; };
struct pw_core {
    struct pw_proxy p;
    struct pw_context *ctx;
    struct pw_properties *props;
    int fd;                         // the kernel's handle for the stream, ours to close
    int ring_fd;                    // what gets mapped: the handle again, or the test ring
    int seq;
    bool info_due;
    struct sync_req *syncs, **sync_tail;
    struct spa_source *kick;
    struct pw_stream *streams;
    struct pw_proxy *proxies;
    struct pw_core *next;
};
static void core_say_info(struct pw_core *c) {
    static const struct spa_dict_item it[] = {{"core.name", "kurono"}, {"core.version", KPW_VERSION}};
    static const struct spa_dict d = SPA_DICT_INIT(it, 2);
    struct pw_core_info i;
    memset(&i, 0, sizeof(i));
    i.id = PW_ID_CORE;
    i.cookie = 1;
    i.user_name = "user";
    i.host_name = "kurono";
    i.version = KPW_VERSION;
    i.name = "kurono";
    i.change_mask = PW_CORE_CHANGE_MASK_ALL;
    i.props = (struct spa_dict *)&d;
    spa_hook_list_call(&c->p.ev, struct pw_core_events, info, 0, &i);
}
static void core_kick(void *data, uint64_t n) {
    struct pw_core *c = data;
    (void)n;
    if (c->info_due) { c->info_due = false; core_say_info(c); }
    while (c->syncs) {
        struct sync_req *s = c->syncs;
        if (!(c->syncs = s->next)) c->sync_tail = &c->syncs;
        uint32_t id = s->id;
        int seq = s->seq;
        free(s);
        spa_hook_list_call(&c->p.ev, struct pw_core_events, done, 0, id, seq);
    }
}
static int c_add_listener(void *o, struct spa_hook *h, const struct pw_core_events *e, void *d) {
    struct pw_core *c = o;
    spa_hook_list_append(&c->p.ev, h, e, d);
    c->info_due = true;
    spa_loop_utils_signal_event(c->ctx->loop->utils, c->kick);
    return 0;
}
static int c_hello(void *o, uint32_t v) { (void)o; (void)v; return 0; }
static int c_sync(void *o, uint32_t id, int seq) {
    struct pw_core *c = o;
    (void)seq;
    struct sync_req *s = calloc(1, sizeof(*s));
    if (!s) return -ENOMEM;
    c->seq = (c->seq + 1) & SPA_ASYNC_SEQ_MASK;
    s->id = id;
    s->seq = SPA_RESULT_RETURN_ASYNC(c->seq);
    *c->sync_tail = s;
    c->sync_tail = &s->next;
    int r = s->seq;
    spa_loop_utils_signal_event(c->ctx->loop->utils, c->kick);
    return r;
}
static int c_pong(void *o, uint32_t id, int seq) { (void)o; (void)id; (void)seq; return 0; }
static int c_error(void *o, uint32_t id, int seq, int res, const char *msg) {
    (void)o;
    say("the program reports an error on %u seq %d: %d %s", id, seq, res, msg ? msg : "");
    return 0;
}
static int r_add_listener(void *o, struct spa_hook *h, const struct pw_registry_events *e, void *d) {
    spa_hook_list_append(&((struct pw_proxy *)o)->ev, h, e, d);       // nothing is ever announced
    return 0;
}
static void *r_bind(void *o, uint32_t id, const char *type, uint32_t v, size_t us) {
    static int said;
    (void)o; (void)id; (void)type; (void)v; (void)us;
    kpw_missing("pw_registry_bind", &said);
    return NULL;
}
static int r_destroy(void *o, uint32_t id) { (void)o; (void)id; return -EPERM; }
static const struct pw_registry_methods registry_methods = {PW_VERSION_REGISTRY_METHODS, .add_listener = r_add_listener, .bind = r_bind, .destroy = r_destroy};
static struct pw_registry *c_get_registry(void *o, uint32_t version, size_t us) {
    struct pw_core *c = o;
    struct pw_proxy *p = calloc(1, sizeof(*p) + us);
    (void)version;
    if (!p) return NULL;
    p->iface = SPA_INTERFACE_INIT(PW_TYPE_INTERFACE_Registry, PW_VERSION_REGISTRY, &registry_methods, p);
    p->kind = K_REGISTRY;
    p->core = c;
    p->user = p + 1;
    spa_hook_list_init(&p->ev);
    spa_hook_list_init(&p->pev);
    p->next = c->proxies;
    c->proxies = p;
    return (struct pw_registry *)p;
}
static void *c_create_object(void *o, const char *factory, const char *type, uint32_t v, const struct spa_dict *props, size_t us) {
    static int said;
    (void)o; (void)factory; (void)type; (void)v; (void)props; (void)us;
    kpw_missing("pw_core_create_object", &said);
    return NULL;
}
static int c_destroy(void *o, void *proxy) { (void)o; pw_proxy_destroy(proxy); return 0; }
static const struct pw_core_methods core_methods = {
    PW_VERSION_CORE_METHODS,
    .add_listener = c_add_listener, .hello = c_hello, .sync = c_sync, .pong = c_pong, .error = c_error,
    .get_registry = c_get_registry, .create_object = c_create_object, .destroy = c_destroy,
};

SPA_EXPORT struct pw_context *pw_context_new(struct pw_loop *loop, struct pw_properties *props, size_t us) {
    struct pw_context *c = calloc(1, sizeof(*c) + us);
    if (!loop || !c) { pw_properties_free(props); free(c); errno = loop ? ENOMEM : EINVAL; return NULL; }
    c->loop = loop;
    c->props = props ? props : pw_properties_new_dict(NULL);
    c->user = us ? c + 1 : NULL;
    return c;
}
SPA_EXPORT void pw_context_destroy(struct pw_context *c) {
    if (!c) return;
    while (c->cores) pw_core_disconnect(c->cores);
    pw_properties_free(c->props);
    free(c);
}
SPA_EXPORT void *pw_context_get_user_data(struct pw_context *c) { return c->user; }
SPA_EXPORT struct pw_loop *pw_context_get_main_loop(struct pw_context *c) { return c->loop; }
SPA_EXPORT const struct pw_properties *pw_context_get_properties(struct pw_context *c) { return c->props; }
SPA_EXPORT int pw_context_update_properties(struct pw_context *c, const struct spa_dict *d) { return pw_properties_update(c->props, d); }

// the descriptor belongs to the core from here on, also when this fails.
SPA_EXPORT struct pw_core *pw_context_connect_fd(struct pw_context *ctx, int fd, struct pw_properties *props, size_t us) {
    if (fd < 0) { pw_properties_free(props); errno = EBADF; return NULL; }
    struct pw_core *c = calloc(1, sizeof(*c) + us);
    if (!c) { close(fd); pw_properties_free(props); return NULL; }
    c->p.iface = SPA_INTERFACE_INIT(PW_TYPE_INTERFACE_Core, PW_VERSION_CORE, &core_methods, c);
    c->p.kind = K_CORE;
    c->p.core = c;
    c->p.user = us ? c + 1 : NULL;
    spa_hook_list_init(&c->p.ev);
    spa_hook_list_init(&c->p.pev);
    c->ctx = ctx;
    c->props = props ? props : pw_properties_new_dict(NULL);
    c->sync_tail = &c->syncs;
    c->fd = c->ring_fd = fd;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    int fl = fcntl(fd, F_GETFL);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    // tests off kurono: the descriptor is a socket and the pictures lie in a file.
    const char *fake = getenv("KPW_FAKE_RING");
    if (fake && *fake) {
        c->ring_fd = open(fake, O_RDWR | O_CLOEXEC);
        if (c->ring_fd < 0) { say("cannot open the test ring %s", fake); c->ring_fd = fd; }
    }
    c->kick = spa_loop_utils_add_event(ctx->loop->utils, core_kick, c);
    if (!c->kick) {
        if (c->ring_fd != fd) close(c->ring_fd);
        close(fd);
        pw_properties_free(c->props);
        free(c);
        errno = ENOMEM;
        return NULL;
    }
    c->next = ctx->cores;
    ctx->cores = c;
    dbg("connected on fd %d", fd);
    return c;
}
SPA_EXPORT struct pw_core *pw_context_connect(struct pw_context *c, struct pw_properties *props, size_t us) {
    static int said;
    (void)c; (void)us;
    if (!said) { said = 1; say("there is no pipewire daemon, only streams the screen cast portal hands out"); }
    pw_properties_free(props);
    errno = EHOSTDOWN;
    return NULL;
}
SPA_EXPORT int pw_core_disconnect(struct pw_core *c) {
    if (!c) return 0;
    while (c->streams) pw_stream_destroy(c->streams);
    while (c->proxies) pw_proxy_destroy(c->proxies);
    spa_hook_list_call_simple(&c->p.pev, struct pw_proxy_events, destroy, 0);
    for (struct pw_core **p = &c->ctx->cores; *p; p = &(*p)->next)
        if (*p == c) { *p = c->next; break; }
    spa_loop_utils_destroy_source(c->ctx->loop->utils, c->kick);
    while (c->syncs) { struct sync_req *s = c->syncs; c->syncs = s->next; free(s); }
    spa_hook_list_clean(&c->p.ev);
    spa_hook_list_clean(&c->p.pev);
    if (c->ring_fd != c->fd) close(c->ring_fd);
    if (c->fd >= 0) close(c->fd);
    pw_properties_free(c->props);
    dbg("disconnected");
    free(c);
    return 0;
}
SPA_EXPORT struct pw_context *pw_core_get_context(struct pw_core *c) { return c->ctx; }
SPA_EXPORT const struct pw_properties *pw_core_get_properties(struct pw_core *c) { return c->props; }
SPA_EXPORT int pw_core_update_properties(struct pw_core *c, const struct spa_dict *d) { return pw_properties_update(c->props, d); }
SPA_EXPORT void *pw_core_get_user_data(struct pw_core *c) { return c->p.user; }
SPA_EXPORT void pw_proxy_destroy(struct pw_proxy *p) {
    if (!p) return;
    if (p->kind == K_CORE) { pw_core_disconnect(p->core); return; }
    for (struct pw_proxy **q = &p->core->proxies; *q; q = &(*q)->next)
        if (*q == p) { *q = p->next; break; }
    spa_hook_list_call_simple(&p->pev, struct pw_proxy_events, destroy, 0);
    spa_hook_list_clean(&p->ev);
    spa_hook_list_clean(&p->pev);
    free(p);
}
SPA_EXPORT void pw_proxy_add_listener(struct pw_proxy *p, struct spa_hook *h, const struct pw_proxy_events *e, void *d) { spa_hook_list_append(&p->pev, h, e, d); }
SPA_EXPORT void pw_proxy_add_object_listener(struct pw_proxy *p, struct spa_hook *h, const void *f, void *d) { spa_hook_list_append(&p->ev, h, f, d); }
SPA_EXPORT void *pw_proxy_get_user_data(struct pw_proxy *p) { return p->user; }
SPA_EXPORT uint32_t pw_proxy_get_id(struct pw_proxy *p) { return p->kind == K_CORE ? PW_ID_CORE : 1; }
SPA_EXPORT uint32_t pw_proxy_get_bound_id(struct pw_proxy *p) { return p->kind == K_CORE ? PW_ID_CORE : SPA_ID_INVALID; }
SPA_EXPORT const char *pw_proxy_get_type(struct pw_proxy *p, uint32_t *version) {
    if (version) *version = p->iface.version;
    return p->iface.type;
}
SPA_EXPORT int pw_proxy_sync(struct pw_proxy *p, int seq) { return c_sync(p->core, pw_proxy_get_id(p), seq); }

#include "kpw_stream.c"
