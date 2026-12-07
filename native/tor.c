/* SPDX-License-Identifier: MIT; derived from cairo cairo-tor-scan-converter.c, see NOTICE */

#include "tor.h"
#include <limits.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#define GRID_X_BITS PX_FIXED_FRAC_BITS
#define GRID_X (1 << GRID_X_BITS)
#define GRID_Y 15
#define GRID_AREA_TO_ALPHA(c) (((c) + ((c) << 4) + 256) >> 9)
#define UNROLL3(x) x x x
#define EDGE_Y_BUCKET_INDEX(y, ymin) (((y) - (ymin)) / GRID_Y)

struct quorem { int32_t quo; int64_t rem; };

struct _pool_chunk {
    size_t size, capacity;
    struct _pool_chunk *prev_chunk;
    int64_t data;
};
#define SIZEOF_POOL_CHUNK (sizeof(struct _pool_chunk) - sizeof(int64_t))

struct pool {
    struct _pool_chunk *current, *first_free;
    jmp_buf *jmp;
    size_t default_capacity;
    char sentinel[SIZEOF_POOL_CHUNK];
};

struct edge {
    struct edge *next, *prev;
    int ytop, height_left, dir, cell;
    struct quorem x, dxdy, dxdy_full;
    int64_t dy;
};

struct polygon {
    int ymin, ymax;
    unsigned y_bucket_capacity;
    struct edge **y_buckets, *y_buckets_embedded[64];
    struct { struct pool base[1]; struct edge embedded[32]; } edge_pool;
};

struct cell {
    struct cell *next;
    int x;
    int16_t uncovered_area, covered_height;
};

struct cell_list {
    struct cell head, tail, *cursor, *rewind;
    struct { struct pool base[1]; struct cell embedded[32]; } cell_pool;
};

struct cell_pair { struct cell *cell1, *cell2; };

struct active_list {
    struct edge head, tail;
    int min_height, is_vertical;
};

struct glitter_scan_converter {
    struct polygon polygon[1];
    struct active_list active[1];
    struct cell_list coverages[1];
    px_half_open_span_t *spans, spans_embedded[64];
    int span_capacity;
    int xmin, xmax, ymin, ymax;
};

static inline struct quorem qr_add(struct quorem a, struct quorem d, int64_t dy) {
    a.quo += d.quo; a.rem += d.rem;
    if (a.rem < 0) { a.quo--; a.rem += dy; }
    else if (a.rem >= dy) { a.quo++; a.rem -= dy; }
    return a;
}

static struct _pool_chunk *pool_chunk_init(struct _pool_chunk *p, struct _pool_chunk *prev, size_t cap) {
    p->prev_chunk = prev; p->size = 0; p->capacity = cap;
    return p;
}

static void pool_init(struct pool *p, jmp_buf *jmp, size_t def_cap, size_t emb_cap) {
    p->jmp = jmp; p->current = (void *)p->sentinel; p->first_free = NULL; p->default_capacity = def_cap;
    pool_chunk_init(p->current, NULL, emb_cap);
}

static void pool_fini(struct pool *p) {
    struct _pool_chunk *c = p->current;
    do {
        while (c) {
            struct _pool_chunk *prev = c->prev_chunk;
            if (c != (void *)p->sentinel) free(c);
            c = prev;
        }
        c = p->first_free;
        p->first_free = NULL;
    } while (c);
}

static void *pool_alloc_slow(struct pool *p, size_t size) {
    size_t cap = size;
    struct _pool_chunk *c = NULL;
    if (size < p->default_capacity) {
        cap = p->default_capacity;
        if ((c = p->first_free)) {
            p->first_free = c->prev_chunk;
            pool_chunk_init(c, p->current, c->capacity);
        }
    }
    if (!c) {
        c = px_malloc(SIZEOF_POOL_CHUNK + cap);
        if (unlikely(!c)) longjmp(*p->jmp, px_error(PX_STATUS_NO_MEMORY));
        pool_chunk_init(c, p->current, cap);
    }
    p->current = c;
    void *obj = (unsigned char *)&c->data + c->size;
    c->size += size;
    return obj;
}

static inline void *pool_alloc(struct pool *p, size_t size) {
    struct _pool_chunk *c = p->current;
    if (size <= c->capacity - c->size) {
        void *obj = (unsigned char *)&c->data + c->size;
        c->size += size;
        return obj;
    }
    return pool_alloc_slow(p, size);
}

static void pool_reset(struct pool *p) {
    struct _pool_chunk *c = p->current;
    if (c != (void *)p->sentinel) {
        while (c->prev_chunk != (void *)p->sentinel) c = c->prev_chunk;
        c->prev_chunk = p->first_free;
        p->first_free = p->current;
    }
    p->current = (void *)p->sentinel;
    p->current->size = 0;
}

static inline void cell_list_rewind(struct cell_list *c) { c->cursor = &c->head; }

static inline void cell_list_maybe_rewind(struct cell_list *c, int x) {
    if (x < c->cursor->x) {
        c->cursor = c->rewind;
        if (x < c->cursor->x) c->cursor = &c->head;
    }
}

static inline void cell_list_reset(struct cell_list *c) {
    cell_list_rewind(c);
    c->head.next = &c->tail;
    pool_reset(c->cell_pool.base);
}

static inline struct cell *cell_list_alloc(struct cell_list *c, struct cell *tail, int x) {
    struct cell *cell = pool_alloc(c->cell_pool.base, sizeof(*cell));
    *cell = (struct cell){ tail->next, x, 0, 0 };
    tail->next = cell;
    return cell;
}

static inline struct cell *cell_list_find(struct cell_list *c, int x) {
    struct cell *tail = c->cursor;
    if (tail->x == x) return tail;
    for (;;) { UNROLL3({ if (tail->next->x > x) break; tail = tail->next; }); }
    if (tail->x != x) tail = cell_list_alloc(c, tail, x);
    return c->cursor = tail;
}

static inline struct cell_pair cell_list_find_pair(struct cell_list *c, int x1, int x2) {
    struct cell_pair p;
    p.cell1 = c->cursor;
    for (;;) { UNROLL3({ if (p.cell1->next->x > x1) break; p.cell1 = p.cell1->next; }); }
    if (p.cell1->x != x1) p.cell1 = cell_list_alloc(c, p.cell1, x1);
    p.cell2 = p.cell1;
    for (;;) { UNROLL3({ if (p.cell2->next->x > x2) break; p.cell2 = p.cell2->next; }); }
    if (p.cell2->x != x2) p.cell2 = cell_list_alloc(c, p.cell2, x2);
    c->cursor = p.cell2;
    return p;
}

static inline void cell_list_add_subspan(struct cell_list *c, int x1, int x2) {
    if (x1 == x2) return;
    int ix1 = x1 >> GRID_X_BITS, fx1 = x1 & (GRID_X - 1);
    int ix2 = x2 >> GRID_X_BITS, fx2 = x2 & (GRID_X - 1);
    if (ix1 != ix2) {
        struct cell_pair p = cell_list_find_pair(c, ix1, ix2);
        p.cell1->uncovered_area += 2 * fx1; p.cell1->covered_height++;
        p.cell2->uncovered_area -= 2 * fx2; p.cell2->covered_height--;
    } else {
        cell_list_find(c, ix1)->uncovered_area += 2 * (fx1 - fx2);
    }
}

static inline void edge_step(struct edge *e, struct quorem d) {
    if (!e->dy) return;
    e->x = qr_add(e->x, d, e->dy);
    e->cell = e->x.quo + (e->x.rem >= e->dy / 2);
}

static void cell_list_render_edge(struct cell_list *cells, struct edge *e, int sign) {
    struct quorem x1 = e->x;
    edge_step(e, e->dxdy_full);
    struct quorem x2 = e->x;
    if (e->dy) {
        struct quorem half = { -(e->dxdy.quo / 2), -(e->dxdy.rem / 2) };
        x1 = qr_add(x1, half, e->dy);
        x2 = qr_add(x2, half, e->dy);
    }
    int ix1 = x1.quo >> GRID_X_BITS, fx1 = x1.quo & (GRID_X - 1);
    int ix2 = x2.quo >> GRID_X_BITS, fx2 = x2.quo & (GRID_X - 1);
    cell_list_maybe_rewind(cells, MIN(ix1, ix2));
    if (ix1 == ix2) {
        struct cell *cell = cell_list_find(cells, ix1);
        cell->covered_height += sign * GRID_Y;
        cell->uncovered_area += sign * (fx1 + fx2) * GRID_Y;
        return;
    }
    if (ix2 < ix1) {
        int t = ix1; ix1 = ix2; ix2 = t;
        t = fx1; fx1 = fx2; fx2 = t;
        struct quorem tx = x1; x1 = x2; x2 = tx;
    }
    int64_t dx = (x2.quo - x1.quo) * e->dy + (x2.rem - x1.rem);
    int64_t tmp = ((ix1 + 1) * GRID_X * e->dy - (x1.quo * e->dy + x1.rem)) * GRID_Y;
    struct quorem y = { (int32_t)(tmp / dx), tmp % dx };
    struct cell_pair pair = cell_list_find_pair(cells, ix1, ix1 + 1);
    pair.cell1->uncovered_area += sign * y.quo * (GRID_X + fx1);
    pair.cell1->covered_height += sign * y.quo;
    int y_last = y.quo;
    if (ix1 + 1 < ix2) {
        struct cell *cell = pair.cell2;
        struct quorem dydx = { (int32_t)(GRID_Y * GRID_X * e->dy / dx), GRID_Y * GRID_X * e->dy % dx };
        ++ix1;
        do {
            y.quo += dydx.quo; y.rem += dydx.rem;
            if (y.rem >= dx) { y.quo++; y.rem -= dx; }
            cell->uncovered_area += sign * (y.quo - y_last) * GRID_X;
            cell->covered_height += sign * (y.quo - y_last);
            y_last = y.quo;
            cell = cell_list_find(cells, ++ix1);
        } while (ix1 != ix2);
        pair.cell2 = cell;
    }
    pair.cell2->uncovered_area += sign * (GRID_Y - y_last) * fx2;
    pair.cell2->covered_height += sign * (GRID_Y - y_last);
}

static px_status_t polygon_reset(struct polygon *p, int ymin, int ymax) {
    unsigned h = (unsigned)(ymax - ymin);
    unsigned nb = (unsigned)EDGE_Y_BUCKET_INDEX(ymax + GRID_Y - 1, ymin);
    pool_reset(p->edge_pool.base);
    if (unlikely(h > 0x7FFFFFFFU - GRID_Y)) goto oom;
    if (nb > p->y_bucket_capacity) {
        if (p->y_buckets != p->y_buckets_embedded) free(p->y_buckets);
        p->y_buckets = p->y_buckets_embedded;
        p->y_bucket_capacity = ARRAY_LENGTH(p->y_buckets_embedded);
        if (nb > p->y_bucket_capacity) {
            if (unlikely(!(p->y_buckets = px_malloc_ab(nb, sizeof(struct edge *))))) {
                p->y_buckets = p->y_buckets_embedded;
                goto oom;
            }
            p->y_bucket_capacity = nb;
        }
    }
    memset(p->y_buckets, 0, nb * sizeof(struct edge *));
    p->ymin = ymin; p->ymax = ymax;
    return PX_STATUS_SUCCESS;
oom:
    p->ymin = p->ymax = 0;
    return PX_STATUS_NO_MEMORY;
}

static void active_list_reset(struct active_list *a) {
    a->head = (struct edge){ .next = &a->tail, .height_left = INT_MAX, .cell = INT_MIN };
    a->tail = (struct edge){ .prev = &a->head, .height_left = INT_MAX, .cell = INT_MAX };
    a->min_height = 0;
    a->is_vertical = 1;
}

static struct edge *merge_sorted_edges(struct edge *a, struct edge *b) {
    struct edge *head, **next = &head, *prev = a->prev;
    if (a->cell <= b->cell) { head = a; }
    else { head = b; b->prev = prev; goto start_b; }
    for (;;) {
        int32_t x = b->cell;
        while (a && a->cell <= x) { prev = a; next = &a->next; a = a->next; }
        b->prev = prev; *next = b;
        if (!a) return head;
    start_b:
        x = a->cell;
        while (b && b->cell <= x) { prev = b; next = &b->next; b = b->next; }
        a->prev = prev; *next = a;
        if (!b) return head;
    }
}

static struct edge *sort_edges(struct edge *list, unsigned level, struct edge **head_out) {
    struct edge *other = list->next;
    if (!other) { *head_out = list; return NULL; }
    struct edge *rem = other->next;
    if (list->cell <= other->cell) {
        *head_out = list; other->next = NULL;
    } else {
        *head_out = other; other->prev = list->prev;
        other->next = list; list->prev = other; list->next = NULL;
    }
    for (unsigned i = 0; i < level && rem; i++) {
        rem = sort_edges(rem, i, &other);
        *head_out = merge_sorted_edges(*head_out, other);
    }
    return rem;
}

static inline void active_merge_bucket(struct active_list *a, struct edge *edges) {
    sort_edges(edges, UINT_MAX, &edges);
    a->head.next = merge_sorted_edges(a->head.next, edges);
}

static inline int can_do_full_row(struct active_list *a) {
    int prev_x = INT_MIN;
    if (a->min_height <= 0) {
        int mh = INT_MAX, iv = 1;
        for (const struct edge *e = a->head.next; e; e = e->next) {
            if (e->height_left < mh) mh = e->height_left;
            iv &= e->dy == 0;
        }
        a->is_vertical = iv; a->min_height = mh;
    }
    if (a->min_height < GRID_Y) return 0;
    for (const struct edge *e = a->head.next; e != &a->tail; e = e->next) {
        int cell = e->cell;
        if (e->dy) {
            struct quorem x = qr_add(e->x, e->dxdy_full, e->dy);
            cell = x.quo + (x.rem >= e->dy / 2);
        }
        if (cell < prev_x) return 0;
        prev_x = cell;
    }
    return 1;
}

static inline int polygon_fill_buckets(struct active_list *a, struct edge *e, int y, struct edge **buckets) {
    int mh = a->min_height, iv = a->is_vertical, max_suby = 0;
    while (e) {
        struct edge *next = e->next;
        int suby = e->ytop - y;
        if (buckets[suby]) buckets[suby]->prev = e;
        e->next = buckets[suby]; e->prev = NULL; buckets[suby] = e;
        if (e->height_left < mh) mh = e->height_left;
        iv &= e->dy == 0;
        if (suby > max_suby) max_suby = suby;
        e = next;
    }
    a->is_vertical = iv; a->min_height = mh;
    return max_suby;
}

static inline void dec(struct active_list *a, struct edge *e, int h) {
    if ((e->height_left -= h) == 0) {
        e->prev->next = e->next; e->next->prev = e->prev;
        a->min_height = -1;
    }
}

static inline void sub_row(struct active_list *a, struct cell_list *cov, unsigned mask) {
    struct edge *e = a->head.next;
    int xstart = INT_MIN, prev_x = INT_MIN, winding = 0;
    cell_list_rewind(cov);
    while (e != &a->tail) {
        struct edge *next = e->next;
        int xend = e->cell;
        if (--e->height_left) {
            edge_step(e, e->dxdy);
            if (e->cell < prev_x) {
                struct edge *pos = e->prev;
                pos->next = next; next->prev = pos;
                do { pos = pos->prev; } while (e->cell < pos->cell);
                pos->next->prev = e; e->next = pos->next; e->prev = pos; pos->next = e;
            } else prev_x = e->cell;
            a->min_height = -1;
        } else {
            e->prev->next = next; next->prev = e->prev;
        }
        winding += e->dir;
        if ((winding & mask) == 0) {
            if (next->cell != xend) { cell_list_add_subspan(cov, xstart, xend); xstart = INT_MIN; }
        } else if (xstart == INT_MIN) xstart = xend;
        e = next;
    }
}

static void full_row(struct active_list *a, struct cell_list *cov, unsigned mask) {
    for (struct edge *l = a->head.next; l != &a->tail; ) {
        dec(a, l, GRID_Y);
        int winding = l->dir;
        struct edge *r = l->next;
        for (;;) {
            dec(a, r, GRID_Y);
            winding += r->dir;
            if ((winding & mask) == 0 && r->next->cell != r->cell) break;
            edge_step(r, r->dxdy_full);
            r = r->next;
        }
        cov->rewind = cov->cursor;
        cell_list_render_edge(cov, l, +1);
        cell_list_render_edge(cov, r, -1);
        l = r->next;
    }
}

static int int_to_grid_scaled(int i, int scale) {
    if (i >= 0) { if (i >= INT_MAX / scale) i = INT_MAX / scale; }
    else { if (i <= INT_MIN / scale) i = INT_MIN / scale; }
    return i * scale;
}

static inline int input_to_grid_y(int in) {
    return (int)(((long long)GRID_Y * in + (1 << (GRID_X_BITS - 1))) >> GRID_X_BITS);
}

static void polygon_add_edge(struct polygon *p, const px_edge_t *edge) {
    int ytop = input_to_grid_y(edge->top), ybot = input_to_grid_y(edge->bottom);
    if (ytop < p->ymin) ytop = p->ymin;
    if (ybot > p->ymax) ybot = p->ymax;
    if (ybot <= ytop) return;

    struct edge *e = pool_alloc(p->edge_pool.base, sizeof(*e));
    e->ytop = ytop; e->height_left = ybot - ytop;
    const px_point_t *p1, *p2;
    if (edge->line.p2.y > edge->line.p1.y) { e->dir = edge->dir; p1 = &edge->line.p1; p2 = &edge->line.p2; }
    else { e->dir = -edge->dir; p1 = &edge->line.p2; p2 = &edge->line.p1; }

    if (p2->x == p1->x) {
        e->cell = e->x.quo = p1->x;
        e->x.rem = 0; e->dxdy = e->dxdy_full = (struct quorem){0, 0}; e->dy = 0;
    } else {
        int64_t Ex = (int64_t)(p2->x - p1->x) * GRID_X;
        int64_t Ey = (int64_t)(p2->y - p1->y) * GRID_Y * (2 << GRID_X_BITS);
        e->dxdy = (struct quorem){ (int32_t)(Ex * (2 << GRID_X_BITS) / Ey), Ex * (2 << GRID_X_BITS) % Ey };
        int64_t tmp = (((int64_t)(2 * ytop + 1) << GRID_X_BITS) - (int64_t)p1->y * GRID_Y * 2) * Ex;
        e->x = (struct quorem){ (int32_t)(tmp / Ey) + p1->x, tmp % Ey };
        if (e->x.rem < 0) { e->x.quo--; e->x.rem += Ey; }
        else if (e->x.rem >= Ey) { e->x.quo++; e->x.rem -= Ey; }
        if (e->height_left >= GRID_Y) {
            tmp = Ex * (2 * GRID_Y << GRID_X_BITS);
            e->dxdy_full = (struct quorem){ (int32_t)(tmp / Ey), tmp % Ey };
        } else e->dxdy_full = (struct quorem){0, 0};
        e->cell = e->x.quo + (e->x.rem >= Ey / 2);
        e->dy = Ey;
    }
    unsigned ix = (unsigned)EDGE_Y_BUCKET_INDEX(e->ytop, p->ymin);
    e->next = p->y_buckets[ix];
    p->y_buckets[ix] = e;
}

static px_status_t blit_a8(struct cell_list *cells, px_span_renderer_t *r,
                           px_half_open_span_t *spans, int y, int h, int xmin, int xmax) {
    struct cell *c = cells->head.next;
    if (c == &cells->tail) return PX_STATUS_SUCCESS;
    int prev_x = xmin, last_x = -1;
    int16_t cover = 0, last_cover = 0;
    while (c->x < xmin) { cover += c->covered_height; c = c->next; }
    cover *= GRID_X * 2;
    unsigned n = 0;
    for (; c->x < xmax; c = c->next) {
        int x = c->x;
        if (x > prev_x && cover != last_cover) {
            spans[n++] = (px_half_open_span_t){ prev_x, GRID_AREA_TO_ALPHA(cover), 0 };
            last_cover = cover; last_x = prev_x;
        }
        cover += c->covered_height * GRID_X * 2;
        int16_t area = cover - c->uncovered_area;
        if (area != last_cover) {
            spans[n++] = (px_half_open_span_t){ x, GRID_AREA_TO_ALPHA(area), 0 };
            last_cover = area; last_x = x;
        }
        prev_x = x + 1;
    }
    if (prev_x <= xmax && cover != last_cover) {
        spans[n++] = (px_half_open_span_t){ prev_x, GRID_AREA_TO_ALPHA(cover), 0 };
        last_cover = cover; last_x = prev_x;
    }
    if (last_x < xmax && last_cover) spans[n++] = (px_half_open_span_t){ xmax, 0, 0 };
    return r->render_rows(r, y, h, spans, n);
}

static void render_scan(struct glitter_scan_converter *conv, unsigned winding_mask,
                        px_span_renderer_t *renderer) {
    int ymin_i = conv->ymin / GRID_Y, ymax_i = conv->ymax / GRID_Y, h = ymax_i - ymin_i;
    int xmin_i = conv->xmin / GRID_X, xmax_i = conv->xmax / GRID_X;
    if (xmin_i >= xmax_i) return;
    struct polygon *poly = conv->polygon;
    struct cell_list *cov = conv->coverages;
    struct active_list *act = conv->active;
    struct edge *buckets[GRID_Y] = { 0 };

    for (int i = 0, j; i < h; i = j) {
        int do_full = 0;
        j = i + 1;
        if (polygon_fill_buckets(act, poly->y_buckets[i], (i + ymin_i) * GRID_Y, buckets) == 0) {
            if (buckets[0]) { active_merge_bucket(act, buckets[0]); buckets[0] = NULL; }
            if (act->head.next == &act->tail) {
                act->min_height = INT_MAX; act->is_vertical = 1;
                while (j < h && !poly->y_buckets[j]) j++;
                continue;
            }
            do_full = can_do_full_row(act);
        }
        if (do_full) {
            full_row(act, cov, winding_mask);
            if (act->is_vertical) {
                while (j < h && !poly->y_buckets[j] && act->min_height >= 2 * GRID_Y) {
                    act->min_height -= GRID_Y; j++;
                }
                if (j != i + 1) {
                    int step_h = (j - (i + 1)) * GRID_Y;
                    for (struct edge *e = act->head.next; e != &act->tail; e = e->next)
                        dec(act, e, step_h);
                }
            }
        } else {
            for (int sub = 0; sub < GRID_Y; sub++) {
                if (buckets[sub]) { active_merge_bucket(act, buckets[sub]); buckets[sub] = NULL; }
                sub_row(act, cov, winding_mask);
            }
        }
        blit_a8(cov, renderer, conv->spans, i + ymin_i, j - i, xmin_i, xmax_i);
        cell_list_reset(cov);
        act->min_height -= GRID_Y;
    }
}

struct _cairo_tor_scan_converter {
    px_scan_converter_t base;
    struct glitter_scan_converter converter[1];
    px_fill_rule_t fill_rule;
    jmp_buf jmp;
};

#define TOR_KEEP ((size_t)1 << 20)
static __thread struct _cairo_tor_scan_converter *tor_spare;

static size_t pool_held(const struct pool *p) {
    size_t bytes = 0;
    for (const struct _pool_chunk *c = p->current; c && c != (const void *)p->sentinel; c = c->prev_chunk)
        bytes += c->capacity;
    for (const struct _pool_chunk *c = p->first_free; c; c = c->prev_chunk) bytes += c->capacity;
    return bytes;
}

static void tor_free(struct _cairo_tor_scan_converter *s) {
    if (s->converter->spans != s->converter->spans_embedded) free(s->converter->spans);
    if (s->converter->polygon->y_buckets != s->converter->polygon->y_buckets_embedded)
        free(s->converter->polygon->y_buckets);
    pool_fini(s->converter->polygon->edge_pool.base);
    pool_fini(s->converter->coverages->cell_pool.base);
    free(s);
}

static void tor_destroy(void *p) {
    struct _cairo_tor_scan_converter *s = p;
    if (!s) return;
    struct glitter_scan_converter *c = s->converter;
    pool_reset(c->polygon->edge_pool.base);
    pool_reset(c->coverages->cell_pool.base);
    size_t held = pool_held(c->polygon->edge_pool.base) + pool_held(c->coverages->cell_pool.base) +
        (size_t)c->span_capacity * sizeof(px_half_open_span_t) +
        (size_t)c->polygon->y_bucket_capacity * sizeof(struct edge *);
    if (tor_spare || held > TOR_KEEP) tor_free(s);
    else tor_spare = s;
}

px_status_t tor_add_edges(void *p, const px_edge_t *edges, int count) {
    struct _cairo_tor_scan_converter *s = p;
    px_status_t st = setjmp(s->jmp);
    if (st) return px_scan_converter_set_error(s, st);
    for (int i = 0; i < count; i++) polygon_add_edge(s->converter->polygon, &edges[i]);
    return PX_STATUS_SUCCESS;
}

static px_status_t tor_generate(void *p, px_span_renderer_t *r) {
    struct _cairo_tor_scan_converter *s = p;
    px_status_t st = setjmp(s->jmp);
    if (st) return px_scan_converter_set_error(s, px_error(st));
    render_scan(s->converter, s->fill_rule == PX_FILL_RULE_WINDING ? ~0u : 1u, r);
    return PX_STATUS_SUCCESS;
}

px_scan_converter_t *tor_create(int xmin, int ymin, int xmax, int ymax,
                                px_fill_rule_t fill_rule, px_antialias_t antialias) {
    (void)antialias;
    struct _cairo_tor_scan_converter *s = tor_spare;
    struct glitter_scan_converter *c;
    if (s) {
        tor_spare = NULL;
        c = s->converter;
    } else {
        if (unlikely(!(s = px_calloc(sizeof(*s))))) return NULL;
        c = s->converter;
        c->polygon->y_buckets = c->polygon->y_buckets_embedded;
        c->polygon->y_bucket_capacity = ARRAY_LENGTH(c->polygon->y_buckets_embedded);
        pool_init(c->polygon->edge_pool.base, &s->jmp, 8192 - sizeof(struct _pool_chunk),
                  sizeof(c->polygon->edge_pool.embedded));
        pool_init(c->coverages->cell_pool.base, &s->jmp, 256 * sizeof(struct cell),
                  sizeof(c->coverages->cell_pool.embedded));
        c->spans = c->spans_embedded;
        c->span_capacity = ARRAY_LENGTH(c->spans_embedded);
    }
    s->base.destroy = tor_destroy;
    s->base.generate = tor_generate;
    s->base.status = PX_STATUS_SUCCESS;
    s->fill_rule = fill_rule;

    active_list_reset(c->active);
    c->coverages->tail = (struct cell){ NULL, INT_MAX, 0, 0 };
    c->coverages->head = (struct cell){ &c->coverages->tail, INT_MIN, 0, 0 };
    c->coverages->rewind = NULL;
    cell_list_rewind(c->coverages);

    int max_spans = 2 * (xmax - xmin + 1) + 2;
    if (max_spans > c->span_capacity) {
        if (c->spans != c->spans_embedded) free(c->spans);
        c->spans = c->spans_embedded;
        c->span_capacity = ARRAY_LENGTH(c->spans_embedded);
        if (unlikely(!(c->spans = px_malloc_ab(max_spans, sizeof(px_half_open_span_t))))) {
            c->spans = c->spans_embedded;
            tor_free(s); return NULL;
        }
        c->span_capacity = max_spans;
    }

    int sxmin = int_to_grid_scaled(xmin, GRID_X), sxmax = int_to_grid_scaled(xmax, GRID_X);
    int symin = int_to_grid_scaled(ymin, GRID_Y), symax = int_to_grid_scaled(ymax, GRID_Y);
    if (polygon_reset(c->polygon, symin, symax)) { tor_free(s); return NULL; }
    c->xmin = sxmin; c->xmax = sxmax; c->ymin = symin; c->ymax = symax;
    return &s->base;
}
