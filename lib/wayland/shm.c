#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "wayland.h"
#include "wayland-server-protocol.h"
#include "server.h"

#define SHM_VIEW_TRIM_BYTES ((size_t)1 << 20)

struct wl_shm_view { char *data; size_t size, dirty_lo, dirty_hi; int refs; };

struct wl_shm_pool {
    struct wl_resource *resource;
    int internal_refcount, external_refcount;
    char *data;
    ssize_t size, new_size;
    bool sigbus_is_impossible;
    struct wl_shm_view *view;
};

struct wl_shm_buffer {
    struct wl_resource *resource;
    struct wl_client *client;
    struct wl_listener client_destroy_listener;
    int32_t width, height, stride, offset;
    uint32_t format;
    struct wl_shm_pool *pool;
};

static _Thread_local struct { struct wl_shm_pool *pool; int count; bool fallback; } sigbus;
static _Thread_local struct { sigjmp_buf env; const char *low, *high; volatile bool on; } guard;
static struct sigaction previous_sigbus;
static bool sigbus_installed;

static void finish_resize(struct wl_shm_pool *pool) {
    if (pool->size == pool->new_size) return;
    void *data = mremap(pool->data, (size_t)pool->size, (size_t)pool->new_size, MREMAP_MAYMOVE);
    if (data == MAP_FAILED) {
        if (pool->resource) wl_resource_post_error(pool->resource, WL_SHM_ERROR_INVALID_FD, "failed mremap");
        return;
    }
    pool->data = data; pool->size = pool->new_size;
}
static void pool_unref(struct wl_shm_pool *pool, bool external) {
    if (external) { if (--pool->external_refcount < 0) abort(); if (!pool->external_refcount) finish_resize(pool); }
    else if (--pool->internal_refcount < 0) abort();
    if (pool->internal_refcount + pool->external_refcount > 0) return;
    munmap(pool->data, (size_t)pool->size);
    wl_shm_view_unref(pool->view);
    free(pool);
}
static void destroy_self(struct wl_client *client, struct wl_resource *r) { (void)client; wl_resource_destroy(r); }

static void destroy_buffer(struct wl_resource *r) {
    struct wl_shm_buffer *b = wl_resource_get_user_data(r);
    if (b->client) wl_list_remove(&b->client_destroy_listener.link);
    pool_unref(b->pool, false);
    free(b);
}
static const struct wl_buffer_interface buffer_implementation = { destroy_self };

static bool format_supported(struct wl_client *client, uint32_t format) {
    if (format == WL_SHM_FORMAT_ARGB8888 || format == WL_SHM_FORMAT_XRGB8888) return true;
    const uint32_t *p;
    wl_array_for_each(p, server_shm_formats(wl_client_get_display(client))) if (*p == format) return true;
    return false;
}
static void buffer_client_destroyed(struct wl_listener *l, void *data) {
    struct wl_shm_buffer *b = wl_container_of(l, b, client_destroy_listener);
    (void)data; b->client = NULL; wl_list_remove(&b->client_destroy_listener.link);
}
static void pool_create_buffer(struct wl_client *client, struct wl_resource *r, uint32_t id,
        int32_t offset, int32_t width, int32_t height, int32_t stride, uint32_t format) {
    struct wl_shm_pool *pool = wl_resource_get_user_data(r);
    if (!format_supported(client, format)) {
        wl_resource_post_error(r, WL_SHM_ERROR_INVALID_FORMAT, "invalid format 0x%x", format);
        return;
    }
    if (offset < 0 || width <= 0 || height <= 0 || stride < width || INT32_MAX / stride < height ||
            offset > pool->size - (ssize_t)stride * height) {
        wl_resource_post_error(r, WL_SHM_ERROR_INVALID_STRIDE,
            "invalid width, height or stride (%dx%d, %u)", width, height, stride);
        return;
    }
    struct wl_shm_buffer *b = calloc(1, sizeof(*b));
    if (!b) { wl_client_post_no_memory(client); return; }
    *b = (struct wl_shm_buffer){ .client = client, .width = width, .height = height, .stride = stride,
        .format = format, .offset = offset, .pool = pool,
        .client_destroy_listener = { .notify = buffer_client_destroyed } };
    wl_client_add_destroy_listener(client, &b->client_destroy_listener);
    pool->internal_refcount++;
    if (!(b->resource = wl_resource_create(client, &wl_buffer_interface, 1, id))) {
        wl_client_post_no_memory(client);
        wl_list_remove(&b->client_destroy_listener.link);
        pool_unref(pool, false); free(b);
        return;
    }
    wl_resource_set_implementation(b->resource, &buffer_implementation, b, destroy_buffer);
}
static void destroy_pool(struct wl_resource *r) {
    struct wl_shm_pool *pool = wl_resource_get_user_data(r);
    pool->resource = NULL; pool_unref(pool, false);
}
static void pool_resize(struct wl_client *client, struct wl_resource *r, int32_t size) {
    struct wl_shm_pool *pool = wl_resource_get_user_data(r);
    (void)client;
    if (size < pool->size) { wl_resource_post_error(r, WL_SHM_ERROR_INVALID_FD, "shrinking pool invalid"); return; }
    pool->new_size = size;
    if (!pool->external_refcount) finish_resize(pool);
}
static const struct wl_shm_pool_interface pool_implementation = { pool_create_buffer, destroy_self, pool_resize };

static void shm_create_pool(struct wl_client *client, struct wl_resource *r, uint32_t id, int fd, int32_t size) {
    if (size <= 0) { wl_resource_post_error(r, WL_SHM_ERROR_INVALID_STRIDE, "invalid size (%d)", size); close(fd); return; }
    struct wl_shm_pool *pool = calloc(1, sizeof(*pool));
    if (!pool) { wl_client_post_no_memory(client); close(fd); return; }
    int seals = fcntl(fd, F_GET_SEALS);
    struct stat st;
    pool->sigbus_is_impossible = seals > 0 && (seals & F_SEAL_SHRINK) && fstat(fd, &st) >= 0 && st.st_size >= size;
    pool->internal_refcount = 1; pool->size = pool->new_size = size;
    pool->data = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pool->data == MAP_FAILED) {
        wl_resource_post_error(r, WL_SHM_ERROR_INVALID_FD, "failed mmap fd %d: %s", fd, strerror(errno));
        free(pool); close(fd); return;
    }
    close(fd);
    if (!(pool->resource = wl_resource_create(client, &wl_shm_pool_interface, wl_resource_get_version(r), id))) {
        wl_client_post_no_memory(client); munmap(pool->data, (size_t)pool->size); free(pool); return;
    }
    wl_resource_set_implementation(pool->resource, &pool_implementation, pool, destroy_pool);
}
static const struct wl_shm_interface shm_implementation = { shm_create_pool, destroy_self };

static void bind_shm(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *r = wl_resource_create(client, &wl_shm_interface, (int)version, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &shm_implementation, data, NULL);
    wl_shm_send_format(r, WL_SHM_FORMAT_ARGB8888);
    wl_shm_send_format(r, WL_SHM_FORMAT_XRGB8888);
    const uint32_t *p;
    wl_array_for_each(p, server_shm_formats(wl_client_get_display(client))) wl_shm_send_format(r, *p);
}
int wl_display_init_shm(struct wl_display *d) { return wl_global_create(d, &wl_shm_interface, 2, NULL, bind_shm) ? 0 : -1; }
struct wl_shm_buffer *wl_shm_buffer_get(struct wl_resource *r) {
    return (r && wl_resource_instance_of(r, &wl_buffer_interface, &buffer_implementation)) ? wl_resource_get_user_data(r) : NULL;
}
int32_t wl_shm_buffer_get_stride(const struct wl_shm_buffer *b) { return b->stride; }
uint32_t wl_shm_buffer_get_format(const struct wl_shm_buffer *b) { return b->format; }
int32_t wl_shm_buffer_get_width(const struct wl_shm_buffer *b) { return b->width; }
int32_t wl_shm_buffer_get_height(const struct wl_shm_buffer *b) { return b->height; }
void *wl_shm_buffer_get_data(struct wl_shm_buffer *b) { return b->pool->data + b->offset; }
struct wl_shm_pool *wl_shm_buffer_ref_pool(struct wl_shm_buffer *b) { b->pool->external_refcount++; return b->pool; }
void wl_shm_pool_unref(struct wl_shm_pool *pool) { pool_unref(pool, true); }

static void reraise_sigbus(void) { sigaction(SIGBUS, &previous_sigbus, NULL); raise(SIGBUS); }

static void sigbus_handler(int signum, siginfo_t *info, void *context) {
    (void)signum; (void)context;
    if (guard.on && (const char *)info->si_addr >= guard.low && (const char *)info->si_addr < guard.high) {
        guard.on = false; siglongjmp(guard.env, 1);
    }
    struct wl_shm_pool *pool = sigbus.pool;
    if (!pool || (char *)info->si_addr < pool->data || (char *)info->si_addr >= pool->data + pool->size) {
        reraise_sigbus(); return;
    }
    sigbus.fallback = true;
    if (mmap(pool->data, (size_t)pool->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0) == MAP_FAILED)
        reraise_sigbus();
}
static void install_sigbus(void) {
    if (sigbus_installed) return;
    struct sigaction a = { .sa_sigaction = sigbus_handler, .sa_flags = SA_SIGINFO | SA_NODEFER };
    sigemptyset(&a.sa_mask); sigaction(SIGBUS, &a, &previous_sigbus); sigbus_installed = true;
}
void wl_shm_prepare_threads(void) { install_sigbus(); }

void wl_shm_view_trim(struct wl_shm_view *v, size_t start, size_t end) {
    if (!v || v->size < SHM_VIEW_TRIM_BYTES || end <= start) return;
    if (end > v->size) end = v->size;
    if (start < v->dirty_lo) v->dirty_lo = start;
    if (end > v->dirty_hi) v->dirty_hi = end;
}
void wl_shm_view_unref(struct wl_shm_view *v) {
    if (!v) return;
    if (--v->refs > 0) {
        if (v->refs == 1 && v->dirty_hi > v->dirty_lo) {
            static uintptr_t page;
            if (!page) { long p = sysconf(_SC_PAGESIZE); page = p > 0 ? (uintptr_t)p : 4096; }
            uintptr_t base = (uintptr_t)v->data;
            uintptr_t lo = (base + v->dirty_lo) & ~(page - 1), hi = (base + v->dirty_hi + page - 1) & ~(page - 1);
            if (lo < base) lo = base;
            if (hi > base + v->size) hi = base + v->size;
            if (hi > lo) madvise((void *)lo, hi - lo, MADV_DONTNEED);
            v->dirty_lo = SIZE_MAX; v->dirty_hi = 0;
        }
        return;
    }
    munmap(v->data, v->size); free(v);
}
struct wl_shm_view *wl_shm_buffer_view(struct wl_shm_buffer *b, size_t *offset) {
    struct wl_shm_pool *pool = b->pool;
    size_t end = (size_t)b->offset + (size_t)b->stride * (size_t)b->height;
    if (!pool->view || pool->view->size < end) {
        struct wl_shm_view *v = calloc(1, sizeof(*v));
        if (!v) return NULL;
        v->size = (size_t)(pool->new_size > pool->size ? pool->new_size : pool->size);
        if (v->size < end || (v->data = mremap(pool->view ? pool->view->data : pool->data, 0, v->size, MREMAP_MAYMOVE)) == MAP_FAILED) {
            free(v); return NULL;
        }
        if (!pool->view && mprotect(v->data, v->size, PROT_READ) != 0) { munmap(v->data, v->size); free(v); return NULL; }
        v->dirty_lo = SIZE_MAX; v->refs = 1;
        wl_shm_view_unref(pool->view); pool->view = v;
    }
    pool->view->refs++; *offset = (size_t)b->offset;
    return pool->view;
}
bool wl_shm_view_copy(const struct wl_shm_view *v, size_t offset, size_t stride, size_t row, int rows, void *dst) {
    if (rows <= 0) return true;
    if (offset > v->size || stride * (size_t)(rows - 1) + row > v->size - offset) return false;
    guard.low = v->data; guard.high = v->data + v->size;
    if (sigsetjmp(guard.env, 0)) return false;
    guard.on = true; atomic_signal_fence(memory_order_seq_cst);
    const char *src = v->data + offset; char *out = dst;
    if (stride == row) memcpy(out, src, row * (size_t)rows);
    else for (int y = 0; y < rows; y++) memcpy(out + (size_t)y * row, src + (size_t)y * stride, row);
    atomic_signal_fence(memory_order_seq_cst); guard.on = false;
    return true;
}
void wl_shm_buffer_post_access_error(struct wl_shm_buffer *b) {
    if (b->resource) wl_resource_post_error(b->resource, WL_SHM_ERROR_INVALID_FD, "error accessing SHM buffer");
    else if (b->client) wl_client_post_implementation_error(b->client,
        "Error accessing SHM buffer of a wl_buffer resource which has already been destroyed");
}
void wl_shm_buffer_begin_access(struct wl_shm_buffer *b) {
    if (b->pool->sigbus_is_impossible) return;
    install_sigbus();
    if (sigbus.pool && sigbus.pool != b->pool) abort();
    sigbus.pool = b->pool; sigbus.count++;
}
void wl_shm_buffer_end_access(struct wl_shm_buffer *b) {
    if (b->pool->sigbus_is_impossible) return;
    if (sigbus.count < 1) abort();
    if (--sigbus.count == 0) {
        if (sigbus.fallback) { wl_shm_buffer_post_access_error(b); sigbus.fallback = false; }
        sigbus.pool = NULL;
    }
}
