#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include "wire.h"

enum source_kind { SOURCE_FD, SOURCE_TIMER, SOURCE_IDLE, SOURCE_TIMERS };

struct wl_event_source {
    struct wl_event_loop *loop;
    struct wl_list link;
    enum source_kind kind;
    int fd, heap_index;
    bool removed;
    union {
        wl_event_loop_fd_func_t fd;
        wl_event_loop_timer_func_t timer;
        wl_event_loop_idle_func_t idle;
    } func;
    void *data;
    struct timespec deadline;
    struct wl_event_source *next_due;
};

#define SLAB_SOURCES 32
struct slab { struct slab *next; struct wl_event_source sources[SLAB_SOURCES]; };

struct wl_event_loop {
    int epoll_fd;
    struct wl_event_source timers;
    struct wl_event_source **heap;
    uint32_t heap_len, heap_cap;
    struct wl_list idle_list, destroy_list, free_list;
    struct slab *slabs;
    bool clock;
    wl_event_loop_wake_func_t wake;
    void *wake_data;
};

static bool slab_add(struct wl_event_loop *loop) {
    struct slab *slab = malloc(sizeof(*slab));
    if (!slab) return false;
    slab->next = loop->slabs; loop->slabs = slab;
    for (int i = 0; i < SLAB_SOURCES; i++) wl_list_insert(loop->free_list.prev, &slab->sources[i].link);
    return true;
}
struct wl_event_loop *wl_event_loop_create(void) {
    struct wl_event_loop *loop = calloc(1, sizeof(*loop));
    if (!loop) return NULL;
    if ((loop->epoll_fd = epoll_create1(EPOLL_CLOEXEC)) < 0) { free(loop); return NULL; }
    loop->timers = (struct wl_event_source){ .loop = loop, .kind = SOURCE_TIMERS, .fd = -1 };
    wl_list_init(&loop->timers.link); wl_list_init(&loop->idle_list);
    wl_list_init(&loop->destroy_list); wl_list_init(&loop->free_list);
    if (!slab_add(loop)) { close(loop->epoll_fd); free(loop); return NULL; }
    return loop;
}
static struct wl_event_source *source_new(struct wl_event_loop *loop, enum source_kind kind, int fd, void *data) {
    if (wl_list_empty(&loop->free_list) && !slab_add(loop)) return NULL;
    struct wl_event_source *s = wl_container_of(loop->free_list.next, s, link);
    wl_list_remove(&s->link);
    *s = (struct wl_event_source){ .loop = loop, .kind = kind, .fd = fd, .data = data, .heap_index = -1 };
    wl_list_init(&s->link);
    return s;
}
void wl_event_loop_destroy(struct wl_event_loop *loop) {
    for (struct slab *s = loop->slabs, *next; s; s = next) { next = s->next; free(s); }
    if (loop->timers.fd >= 0) close(loop->timers.fd);
    free(loop->heap); close(loop->epoll_fd); free(loop);
}
static uint32_t epoll_events(uint32_t mask) {
    return (mask & WL_EVENT_READABLE ? EPOLLIN : 0) | (mask & WL_EVENT_WRITABLE ? EPOLLOUT : 0);
}
static struct wl_event_source *add_fd(struct wl_event_loop *loop, int fd, bool owned, uint32_t mask,
        wl_event_loop_fd_func_t func, void *data) {
    int use_fd = owned ? fd : fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (use_fd < 0) return NULL;
    struct wl_event_source *s = source_new(loop, SOURCE_FD, use_fd, data);
    if (!s) { if (!owned) close(use_fd); return NULL; }
    s->func.fd = func;
    struct epoll_event ep = { .events = epoll_events(mask), .data.ptr = s };
    if (epoll_ctl(loop->epoll_fd, EPOLL_CTL_ADD, use_fd, &ep) < 0) {
        if (!owned) close(use_fd);
        wl_list_insert(&loop->free_list, &s->link);
        return NULL;
    }
    return s;
}
struct wl_event_source *wl_event_loop_add_fd(struct wl_event_loop *loop, int fd, uint32_t mask,
        wl_event_loop_fd_func_t func, void *data) { return add_fd(loop, fd, false, mask, func, data); }
struct wl_event_source *loop_add_owned_fd(struct wl_event_loop *loop, int fd, uint32_t mask,
        wl_event_loop_fd_func_t func, void *data) { return add_fd(loop, fd, true, mask, func, data); }
int wl_event_source_get_fd(struct wl_event_source *s) { return s->fd; }
int wl_event_source_fd_update(struct wl_event_source *s, uint32_t mask) {
    struct epoll_event ep = { .events = epoll_events(mask), .data.ptr = s };
    return epoll_ctl(s->loop->epoll_fd, EPOLL_CTL_MOD, s->fd, &ep);
}
static inline bool before(const struct timespec *a, const struct timespec *b) {
    return a->tv_sec < b->tv_sec || (a->tv_sec == b->tv_sec && a->tv_nsec < b->tv_nsec);
}
static void heap_swap(struct wl_event_loop *l, int a, int b) {
    struct wl_event_source *t = l->heap[a]; l->heap[a] = l->heap[b]; l->heap[b] = t;
    l->heap[a]->heap_index = a; l->heap[b]->heap_index = b;
}
static void heap_sift(struct wl_event_loop *l, int i) {
    for (int p; i > 0 && before(&l->heap[i]->deadline, &l->heap[(p = (i - 1) / 2)]->deadline); i = p)
        heap_swap(l, i, p);
    for (;;) {
        int a = 2 * i + 1, b = a + 1, m = i;
        if (a < (int)l->heap_len && before(&l->heap[a]->deadline, &l->heap[m]->deadline)) m = a;
        if (b < (int)l->heap_len && before(&l->heap[b]->deadline, &l->heap[m]->deadline)) m = b;
        if (m == i) return;
        heap_swap(l, i, m); i = m;
    }
}
static void heap_unset(struct wl_event_loop *l, struct wl_event_source *s) {
    int i = s->heap_index;
    if (i < 0) return;
    if (i != (int)--l->heap_len) { heap_swap(l, i, (int)l->heap_len); heap_sift(l, i); }
    s->heap_index = -1;
}
static void timers_arm(struct wl_event_loop *l) {
    struct itimerspec spec = { 0 };
    if (l->heap_len) spec.it_value = l->heap[0]->deadline;
    timerfd_settime(l->timers.fd, TFD_TIMER_ABSTIME, &spec, NULL);
}
static int timers_dispatch(struct wl_event_loop *l) {
    uint64_t exp;
    if (read(l->timers.fd, &exp, sizeof(exp)) < 0 && errno != EAGAIN) return -1;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    struct wl_event_source *due = NULL;
    while (l->heap_len && !before(&now, &l->heap[0]->deadline)) {
        struct wl_event_source *root = l->heap[0];
        heap_unset(l, root);
        root->next_due = due; due = root;
    }
    timers_arm(l);
    for (struct wl_event_source *next; due; due = next) {
        next = due->next_due; due->next_due = NULL;
        if (!due->removed) due->func.timer(due->data);
    }
    return 0;
}
struct wl_event_source *wl_event_loop_add_timer(struct wl_event_loop *l,
        wl_event_loop_timer_func_t func, void *data) {
    if (l->timers.fd < 0) {
        int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
        if (fd < 0) return NULL;
        struct epoll_event ep = { .events = EPOLLIN, .data.ptr = &l->timers };
        if (epoll_ctl(l->epoll_fd, EPOLL_CTL_ADD, fd, &ep) < 0) { close(fd); return NULL; }
        l->timers.fd = fd;
    }
    if (!wire_grow((void **)&l->heap, &l->heap_cap, l->heap_len + 1, sizeof(*l->heap))) return NULL;
    struct wl_event_source *s = source_new(l, SOURCE_TIMER, -1, data);
    if (s) s->func.timer = func;
    return s;
}
int wl_event_source_timer_update(struct wl_event_source *s, int ms_delay) {
    struct wl_event_loop *l = s->loop;
    if (ms_delay > 0) {
        struct timespec dl;
        clock_gettime(CLOCK_MONOTONIC, &dl);
        dl.tv_sec += ms_delay / 1000;
        if ((dl.tv_nsec += (long)(ms_delay % 1000) * 1000000L) >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
        bool was_first = l->heap_len && l->heap[0] == s;
        s->deadline = dl;
        if (s->heap_index < 0) {
            if (!wire_grow((void **)&l->heap, &l->heap_cap, l->heap_len + 1, sizeof(*l->heap))) return -1;
            s->heap_index = (int)l->heap_len; l->heap[l->heap_len++] = s;
        }
        heap_sift(l, s->heap_index);
        if (was_first || l->heap[0] == s) timers_arm(l);
    } else if (s->heap_index >= 0) {
        bool was_first = l->heap[0] == s;
        heap_unset(l, s);
        if (was_first) timers_arm(l);
    }
    return 0;
}
struct wl_event_source *wl_event_loop_add_idle(struct wl_event_loop *l,
        wl_event_loop_idle_func_t func, void *data) {
    struct wl_event_source *s = source_new(l, SOURCE_IDLE, -1, data);
    if (!s) return NULL;
    s->func.idle = func;
    wl_list_insert(l->idle_list.prev, &s->link);
    return s;
}
int wl_event_source_remove(struct wl_event_source *s) {
    struct wl_event_loop *l = s->loop;
    if (s->fd >= 0 && s->kind == SOURCE_FD) {
        epoll_ctl(l->epoll_fd, EPOLL_CTL_DEL, s->fd, NULL); close(s->fd); s->fd = -1;
    }
    if (s->kind == SOURCE_TIMER && !s->removed) {
        bool was_first = l->heap_len && l->heap[0] == s;
        heap_unset(l, s);
        if (was_first) timers_arm(l);
    }
    s->removed = true;
    wl_list_remove(&s->link); wl_list_insert(&l->destroy_list, &s->link);
    return 0;
}
static uint64_t clock_ns(clockid_t id) {
    struct timespec t;
    return clock_gettime(id, &t) == 0 ? (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec : 0;
}
static bool dispatch_idle(struct wl_event_loop *l) {
    struct wl_list pending;
    wl_list_init(&pending); wl_list_insert_list(&pending, &l->idle_list); wl_list_init(&l->idle_list);
    bool ran = !wl_list_empty(&pending);
    while (!wl_list_empty(&pending)) {
        struct wl_event_source *s = wl_container_of(pending.next, s, link);
        s->func.idle(s->data); wl_event_source_remove(s);
    }
    return ran;
}
int wl_event_loop_dispatch(struct wl_event_loop *l, int timeout) {
    struct epoll_event ep[32];
    if (dispatch_idle(l) || !wl_list_empty(&l->idle_list)) timeout = 0;
    uint64_t s_ns = l->clock ? clock_ns(CLOCK_MONOTONIC) : 0;
    uint64_t s_cpu = l->clock ? clock_ns(CLOCK_THREAD_CPUTIME_ID) : 0;
    int count = epoll_wait(l->epoll_fd, ep, 32, timeout);
    if (l->clock && l->wake)
        l->wake(l->wake_data, s_ns, clock_ns(CLOCK_MONOTONIC), s_cpu, clock_ns(CLOCK_THREAD_CPUTIME_ID));
    if (count < 0) return -1;
    for (int i = 0; i < count; i++)
        if (ep[i].data.ptr == &l->timers) { if (timers_dispatch(l) < 0) return -1; break; }
    for (int i = 0; i < count; i++) {
        struct wl_event_source *s = ep[i].data.ptr;
        if (s == &l->timers || s->removed || s->fd < 0) continue;
        uint32_t mask = (ep[i].events & EPOLLIN ? WL_EVENT_READABLE : 0) |
            (ep[i].events & EPOLLOUT ? WL_EVENT_WRITABLE : 0) |
            (ep[i].events & EPOLLHUP ? WL_EVENT_HANGUP : 0) |
            (ep[i].events & EPOLLERR ? WL_EVENT_ERROR : 0);
        s->func.fd(s->fd, mask, s->data);
    }
    wl_list_insert_list(&l->free_list, &l->destroy_list); wl_list_init(&l->destroy_list);
    dispatch_idle(l);
    return 0;
}
int wl_event_loop_get_fd(struct wl_event_loop *l) { return l->epoll_fd; }
void wl_event_loop_set_clock(struct wl_event_loop *l, bool enabled) { l->clock = enabled; }
void wl_event_loop_set_wake(struct wl_event_loop *l, wl_event_loop_wake_func_t fn, void *data) {
    l->wake = fn; l->wake_data = data;
}
