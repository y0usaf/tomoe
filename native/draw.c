/* SPDX-License-Identifier: LGPL-2.1-only OR MPL-1.1; derived from cairo 1.18.4 and pixman 0.46.4, see NOTICE */
#include "draw.h"
#include "stroke.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define FIXED_ONE 256
#define MAGIC_FIXED 26388279066624.0
#define TOLERANCE 0.1

#define SCRATCH_SLOTS 8

static __thread struct scratch_slot { void *buffer; size_t capacity; bool lent; } scratch[SCRATCH_SLOTS];

void *dp_scratch_take(size_t bytes, size_t *capacity) {
    struct scratch_slot *fit = NULL, *spare = NULL;
    for (int i = 0; i < SCRATCH_SLOTS; i++) {
        struct scratch_slot *s = &scratch[i];
        if (s->lent) continue;
        if (s->buffer && s->capacity >= bytes && (!fit || s->capacity < fit->capacity)) fit = s;
        if (!spare || s->capacity > spare->capacity) spare = s;
    }
    if (!fit && spare) {
        size_t want = spare->capacity * 2 > bytes ? spare->capacity * 2 : bytes;
        if (want < 4096) want = 4096;
        free(spare->buffer);
        spare->buffer = malloc(want);
        spare->capacity = spare->buffer ? want : 0;
        if (spare->buffer) fit = spare;
    }
    if (!fit) {
        void *buffer = malloc(bytes ? bytes : 1);
        if (capacity) *capacity = buffer ? bytes : 0;
        return buffer;
    }
    fit->lent = true;
    if (capacity) *capacity = fit->capacity;
    return fit->buffer;
}

void *dp_scratch_grow(void *buffer, size_t bytes, size_t *capacity) {
    if (!buffer) return dp_scratch_take(bytes, capacity);
    for (int i = 0; i < SCRATCH_SLOTS; i++) {
        struct scratch_slot *s = &scratch[i];
        if (s->buffer != buffer || !s->lent) continue;
        if (s->capacity >= bytes) {
            if (capacity) *capacity = s->capacity;
            return buffer;
        }
        size_t want = s->capacity * 2 > bytes ? s->capacity * 2 : bytes;
        void *grown = realloc(buffer, want);
        if (!grown) return NULL;
        s->buffer = grown;
        s->capacity = want;
        if (capacity) *capacity = want;
        return grown;
    }
    void *grown = realloc(buffer, bytes);
    if (grown && capacity) *capacity = bytes;
    return grown;
}

void dp_scratch_give(void *buffer) {
    if (!buffer) return;
    for (int i = 0; i < SCRATCH_SLOTS; i++) {
        struct scratch_slot *s = &scratch[i];
        if (s->buffer != buffer || !s->lent) continue;
        s->lent = false;
        if (s->capacity > DP_SCRATCH_KEEP) {
            free(s->buffer);
            s->buffer = NULL;
            s->capacity = 0;
        }
        return;
    }
    free(buffer);
}

void dp_polygon_init(struct dp_polygon *p) {
    memset(p, 0, sizeof(*p));
    p->status = PX_STATUS_SUCCESS;
    p->extents = (px_box_t){ { INT32_MAX, INT32_MAX }, { INT32_MIN, INT32_MIN } };
}

void dp_polygon_set_limit(struct dp_polygon *p, px_box_t limit) {
    p->limit = limit;
    p->has_limit = 1;
    p->limits = &p->limit;
    p->num_limits = 1;
}

void dp_polygon_fini(struct dp_polygon *p) {
    dp_scratch_give(p->edges);
    p->edges = NULL;
    p->count = p->capacity = 0;
}

static inline int32_t i32_max(int32_t a, int32_t b) { return a > b ? a : b; }
static inline int32_t i32_min(int32_t a, int32_t b) { return a < b ? a : b; }
static inline int fixed_floor(int32_t f) { return f >= 0 ? (f >> 8) : -(((-f - 1) >> 8)) - 1; }
static inline int fixed_ceil(int32_t f) { return f > 0 ? (((f - 1) >> 8) + 1) : -((int32_t)(-((uint32_t)f) >> 8)); }

int32_t dp_fixed_from_double(double d) {
    union { double d; int32_t i[2]; } u = { .d = d + MAGIC_FIXED };
    return u.i[0];
}

double dp_fixed_to_double(int32_t f) { return (double)f / FIXED_ONE; }

static inline int32_t edge_x_for_y(const px_point_t *p1, const px_point_t *p2, int32_t y) {
    if (y == p1->y) return p1->x;
    if (y == p2->y) return p2->x;
    int32_t dy = p2->y - p1->y;
    return dy ? p1->x + (int32_t)(((int64_t)(y - p1->y) * (p2->x - p1->x)) / dy) : p1->x;
}

static inline int32_t edge_y_for_x(const px_point_t *p1, const px_point_t *p2, int32_t x) {
    if (x == p1->x) return p1->y;
    if (x == p2->x) return p2->y;
    int32_t dx = p2->x - p1->x;
    return dx ? p1->y + (int32_t)(((int64_t)(x - p1->x) * (p2->y - p1->y)) / dx) : p1->y;
}

static void polygon_add_edges(struct dp_polygon *p, px_point_t p1, px_point_t p2,
                              int32_t top, int32_t bottom, int dir) {
    if (p->count == p->capacity) {
        size_t bytes;
        struct dp_edge *e = dp_scratch_grow(p->edges,
            (size_t)(p->capacity ? p->capacity * 2 : 64) * sizeof(*e), &bytes);
        if (!e || bytes / sizeof(*e) > INT32_MAX) { p->status = PX_STATUS_NO_MEMORY; return; }
        p->edges = e; p->capacity = (int)(bytes / sizeof(*e));
    }
    p->edges[p->count++] = (struct dp_edge){ p1, p2, top, bottom, dir };
    if (top < p->extents.p1.y) p->extents.p1.y = top;
    if (bottom > p->extents.p2.y) p->extents.p2.y = bottom;
    if (p1.x < p->extents.p1.x || p2.x < p->extents.p1.x) {
        int32_t x = edge_x_for_y(&p1, &p2, top), xb = edge_x_for_y(&p1, &p2, bottom);
        if (xb < x) x = xb;
        if (x < p->extents.p1.x) p->extents.p1.x = x;
    }
    if (p1.x > p->extents.p2.x || p2.x > p->extents.p2.x) {
        int32_t x = edge_x_for_y(&p1, &p2, top), xb = edge_x_for_y(&p1, &p2, bottom);
        if (xb > x) x = xb;
        if (x > p->extents.p2.x) p->extents.p2.x = x;
    }
}

static void polygon_add_clipped_edge(struct dp_polygon *p, const px_point_t *p1,
                                     const px_point_t *p2, int32_t top, int32_t bottom, int dir) {
    const px_box_t *lim = &p->limit;
    if (top >= lim->p2.y || bottom <= lim->p1.y) return;
    px_point_t bot_left = { lim->p1.x, lim->p2.y }, top_right = { lim->p2.x, lim->p1.y };
    int32_t top_y = top > lim->p1.y ? top : lim->p1.y;
    int32_t bot_y = bottom < lim->p2.y ? bottom : lim->p2.y;
    int32_t pleft = p1->x < p2->x ? p1->x : p2->x;
    int32_t pright = p1->x > p2->x ? p1->x : p2->x;

    if (lim->p1.x <= pleft && pright <= lim->p2.x) {
        polygon_add_edges(p, *p1, *p2, top_y, bot_y, dir);
    } else if (pright <= lim->p1.x) {
        polygon_add_edges(p, lim->p1, bot_left, top_y, bot_y, dir);
    } else if (lim->p2.x <= pleft) {
        polygon_add_edges(p, top_right, lim->p2, top_y, bot_y, dir);
    } else {
        int32_t ly, ry;
        if ((p1->x <= p2->x) == (p1->y <= p2->y)) {
            if (pleft >= lim->p1.x) ly = top_y;
            else { ly = edge_y_for_x(p1, p2, lim->p1.x); if (edge_x_for_y(p1, p2, ly) < lim->p1.x) ly++; }
            if (ly > bot_y) ly = bot_y;
            if (top_y < ly) { polygon_add_edges(p, lim->p1, bot_left, top_y, ly, dir); top_y = ly; }
            if (pright <= lim->p2.x) ry = bot_y;
            else { ry = edge_y_for_x(p1, p2, lim->p2.x); if (edge_x_for_y(p1, p2, ry) > lim->p2.x) ry--; }
            if (ry < top_y) ry = top_y;
            if (bot_y > ry) { polygon_add_edges(p, top_right, lim->p2, ry, bot_y, dir); bot_y = ry; }
        } else {
            if (pright <= lim->p2.x) ry = top_y;
            else { ry = edge_y_for_x(p1, p2, lim->p2.x); if (edge_x_for_y(p1, p2, ry) > lim->p2.x) ry++; }
            if (ry > bot_y) ry = bot_y;
            if (top_y < ry) { polygon_add_edges(p, top_right, lim->p2, top_y, ry, dir); top_y = ry; }
            if (pleft >= lim->p1.x) ly = bot_y;
            else { ly = edge_y_for_x(p1, p2, lim->p1.x); if (edge_x_for_y(p1, p2, ly) < lim->p1.x) ly--; }
            if (ly < top_y) ly = top_y;
            if (bot_y > ly) { polygon_add_edges(p, lim->p1, bot_left, ly, bot_y, dir); bot_y = ly; }
        }
        if (top_y != bot_y) polygon_add_edges(p, *p1, *p2, top_y, bot_y, dir);
    }
}

void dp_polygon_add_edge(struct dp_polygon *p, px_point_t p1, px_point_t p2, int dir) {
    if (p->status != PX_STATUS_SUCCESS || p1.y == p2.y) return;
    if (p1.y > p2.y) { px_point_t t = p1; p1 = p2; p2 = t; dir = -dir; }
    if (p->has_limit) {
        if (p2.y <= p->limit.p1.y || p1.y >= p->limit.p2.y) return;
        polygon_add_clipped_edge(p, &p1, &p2, p1.y, p2.y, dir);
    } else {
        polygon_add_edges(p, p1, p2, p1.y, p2.y, dir);
    }
}

struct filler { struct dp_polygon *polygon; struct dpoint current, last_move; };

static void filler_line_to(struct filler *f, struct dpoint pt) {
    dp_polygon_add_edge(f->polygon, (px_point_t){ f->current.x, f->current.y },
                        (px_point_t){ pt.x, pt.y }, 1);
    f->current = pt;
}

static void filler_close(struct filler *f) { filler_line_to(f, f->last_move); }

static void filler_move_to(struct filler *f, struct dpoint pt) {
    filler_close(f);
    f->current = f->last_move = pt;
}

static cairo_status_t filler_spline_cb(void *closure, const cairo_point_t *pt, const cairo_slope_t *slope) {
    (void)slope;
    filler_line_to(closure, (struct dpoint){ pt->x, pt->y });
    return CAIRO_STATUS_SUCCESS;
}

static void filler_curve_to(struct filler *f, const px_point_t *p1,
                            const px_point_t *p2, const px_point_t *p3) {
    cairo_point_t a = { f->current.x, f->current.y };
    if (f->polygon->has_limit && !_cairo_spline_intersects(&a, p1, p2, p3, &f->polygon->limit)) {
        filler_line_to(f, (struct dpoint){ p3->x, p3->y });
        return;
    }
    cairo_spline_t spline;
    if (!_cairo_spline_init(&spline, filler_spline_cb, f, &a, p1, p2, p3)) {
        filler_line_to(f, (struct dpoint){ p3->x, p3->y });
        return;
    }
    (void)_cairo_spline_decompose(&spline, TOLERANCE);
    f->current = (struct dpoint){ p3->x, p3->y };
}

void dpath_init(struct dpath *p) {
    memset(p, 0, sizeof(*p));
    p->stroke_is_rectilinear = p->fill_is_rectilinear = 1;
}

void dpath_fini(struct dpath *p) { dp_scratch_give(p->ops); p->ops = NULL; p->count = p->capacity = 0; }

static void extents_add(struct dpath *p, int32_t x, int32_t y) {
    if (!p->has_extents) { p->min = p->max = (struct dpoint){ x, y }; p->has_extents = true; return; }
    if (x < p->min.x) p->min.x = x;
    if (y < p->min.y) p->min.y = y;
    if (x > p->max.x) p->max.x = x;
    if (y > p->max.y) p->max.y = y;
}

static void find_extremes(double a, double b, double c, double *t, int *n) {
    if (a == 0) {
        if (b != 0) { double t0 = -c / (2 * b); if (t0 > 0 && t0 < 1) t[(*n)++] = t0; }
    } else {
        double d = b * b - a * c;
        if (d > 0) {
            double sq = sqrt(d), t0 = (-b - sq) / a, t1 = (-b + sq) / a;
            if (t0 > 0 && t0 < 1) t[(*n)++] = t0;
            if (t1 > 0 && t1 < 1) t[(*n)++] = t1;
        } else if (d == 0) {
            double t0 = -b / a;
            if (t0 > 0 && t0 < 1) t[(*n)++] = t0;
        }
    }
}

static void extents_add_curve(struct dpath *p, const struct dpoint *p0,
                              const struct dpoint *p1, const struct dpoint *p2, const struct dpoint *p3) {
    double x0 = dp_fixed_to_double(p0->x), y0 = dp_fixed_to_double(p0->y);
    double x1 = dp_fixed_to_double(p1->x), y1 = dp_fixed_to_double(p1->y);
    double x2 = dp_fixed_to_double(p2->x), y2 = dp_fixed_to_double(p2->y);
    double x3 = dp_fixed_to_double(p3->x), y3 = dp_fixed_to_double(p3->y);
    double t[4];
    int n = 0;
    find_extremes(-x0 + 3 * x1 - 3 * x2 + x3, x0 - 2 * x1 + x2, -x0 + x1, t, &n);
    find_extremes(-y0 + 3 * y1 - 3 * y2 + y3, y0 - 2 * y1 + y2, -y0 + y1, t, &n);
    extents_add(p, p0->x, p0->y);
    extents_add(p, p3->x, p3->y);
    for (int i = 0; i < n; i++) {
        double tt = t[i], u = 1 - tt;
        double x = x0 * u * u * u + 3 * x1 * tt * u * u + 3 * x2 * tt * tt * u + x3 * tt * tt * tt;
        double y = y0 * u * u * u + 3 * y1 * tt * u * u + 3 * y2 * tt * tt * u + y3 * tt * tt * tt;
        extents_add(p, dp_fixed_from_double(x), dp_fixed_from_double(y));
    }
}

static void path_append(struct dpath *p, int op, const struct dpoint *pts, int n) {
    if (p->failed) return;
    if (p->count == p->capacity) {
        size_t bytes;
        struct dpath_op_entry *ops = dp_scratch_grow(p->ops,
            (size_t)(p->capacity ? p->capacity * 2 : 64) * sizeof(*ops), &bytes);
        if (!ops || bytes / sizeof(*ops) > INT32_MAX) { p->failed = true; return; }
        p->ops = ops; p->capacity = (int)(bytes / sizeof(*ops));
    }
    struct dpath_op_entry *e = &p->ops[p->count++];
    e->op = op;
    for (int i = 0; i < n; i++) e->p[i] = pts[i];
}

static void path_move_to_apply(struct dpath *p) {
    if (!p->needs_move) return;
    p->needs_move = false;
    p->last_move = p->current;
    extents_add(p, p->current.x, p->current.y);
    path_append(p, DP_MOVE, &p->current, 1);
}

static void path_move_to(struct dpath *p, int32_t x, int32_t y) {
    dp_new_sub_path(p);
    p->has_current = true;
    p->current = p->last_move = (struct dpoint){ x, y };
}

static void path_line_to_fixed(struct dpath *p, int32_t x, int32_t y) {
    if (p->failed) return;
    if (!p->has_current) { path_move_to(p, x, y); return; }
    path_move_to_apply(p);
    if (p->failed) return;
    if (p->count > 0 && p->ops[p->count - 1].op != DP_MOVE && x == p->current.x && y == p->current.y) return;
    if (p->stroke_is_rectilinear) p->stroke_is_rectilinear = p->current.x == x || p->current.y == y;
    p->fill_is_rectilinear &= p->stroke_is_rectilinear;
    struct dpoint pt = { x, y };
    extents_add(p, pt.x, pt.y);
    path_append(p, DP_LINE, &pt, 1);
    p->current = pt;
}

void dp_new_sub_path(struct dpath *p) {
    if (p->failed) return;
    if (!p->needs_move) {
        p->fill_is_rectilinear = p->current.x == p->last_move.x || p->current.y == p->last_move.y;
        p->needs_move = true;
    }
    p->has_current = false;
}

void dp_move_to(struct dpath *p, double x, double y) {
    if (!p->failed) path_move_to(p, dp_fixed_from_double(x), dp_fixed_from_double(y));
}

void dp_line_to(struct dpath *p, double x, double y) {
    if (!p->failed) path_line_to_fixed(p, dp_fixed_from_double(x), dp_fixed_from_double(y));
}

void dp_curve_to(struct dpath *p, double x0, double y0, double x1, double y1, double x2, double y2) {
    if (p->failed) return;
    int32_t fx0 = dp_fixed_from_double(x0), fy0 = dp_fixed_from_double(y0);
    int32_t fx1 = dp_fixed_from_double(x1), fy1 = dp_fixed_from_double(y1);
    int32_t fx2 = dp_fixed_from_double(x2), fy2 = dp_fixed_from_double(y2);
    if (p->current.x == fx2 && p->current.y == fy2 &&
        fx1 == fx2 && fx0 == fx2 && fy1 == fy2 && fy0 == fy2) {
        path_line_to_fixed(p, fx2, fy2);
        return;
    }
    if (!p->has_current) path_move_to(p, fx0, fy0);
    path_move_to_apply(p);
    if (p->failed) return;
    if (p->count > 0 && p->ops[p->count - 1].op == DP_LINE) {
        struct dpoint prev_pt = p->current;
        if (p->count >= 2) {
            const struct dpath_op_entry *prev = &p->ops[p->count - 2];
            prev_pt = prev->p[prev->op == DP_CURVE ? 2 : 0];
        }
        if (prev_pt.x == p->current.x && prev_pt.y == p->current.y) p->count--;
    }
    struct dpoint pts[3] = { { fx0, fy0 }, { fx1, fy1 }, { fx2, fy2 } };
    p->has_curve_to = true;
    p->stroke_is_rectilinear = p->fill_is_rectilinear = 0;
    extents_add_curve(p, &p->current, &pts[0], &pts[1], &pts[2]);
    path_append(p, DP_CURVE, pts, 3);
    p->current = pts[2];
}

void dp_close_path(struct dpath *p) {
    if (p->failed || !p->has_current) return;
    path_line_to_fixed(p, p->last_move.x, p->last_move.y);
    if (p->failed) return;
    if (p->count > 0 && p->ops[p->count - 1].op == DP_LINE) p->count--;
    p->needs_move = true;
    path_append(p, DP_CLOSE, NULL, 0);
}

static void path_rel_line_to(struct dpath *p, double dx, double dy) {
    if (p->has_current)
        path_line_to_fixed(p, p->current.x + dp_fixed_from_double(dx),
                           p->current.y + dp_fixed_from_double(dy));
}

void dp_rectangle(struct dpath *p, double x, double y, double w, double h) {
    if (p->failed) return;
    dp_move_to(p, x, y);
    path_rel_line_to(p, w, 0);
    path_rel_line_to(p, 0, h);
    path_rel_line_to(p, -w, 0);
    dp_close_path(p);
}

static double arc_max_angle_for_tolerance(double tol) {
    static const struct { double angle, err; } table[] = {
        { M_PI / 1.0,  0.0185185185185185036127 }, { M_PI / 2.0,  0.000272567143730179811158 },
        { M_PI / 3.0,  2.38647043651461047433e-05 }, { M_PI / 4.0,  4.2455377443222443279e-06 },
        { M_PI / 5.0,  1.11281001494389081528e-06 }, { M_PI / 6.0,  3.72662000942734705475e-07 },
        { M_PI / 7.0,  1.47783685574284411325e-07 }, { M_PI / 8.0,  6.63240432022601149057e-08 },
        { M_PI / 9.0,  3.2715520137536980553e-08 },  { M_PI / 10.0, 1.73863223499021216974e-08 },
        { M_PI / 11.0, 9.81410988043554039085e-09 },
    };
    int i, n = (int)(sizeof(table) / sizeof(*table));
    for (i = 0; i < n; i++) if (table[i].err < tol) return table[i].angle;
    double angle;
    i++;
    do { angle = M_PI / i++; }
    while (2.0 / 27.0 * pow(sin(angle / 4), 6) / pow(cos(angle / 4), 2) > tol && i < 1000);
    return angle;
}

static void arc_segment(struct dpath *p, double xc, double yc, double r, double a, double b) {
    double sa = r * sin(a), ca = r * cos(a), sb = r * sin(b), cb = r * cos(b);
    double h = 4.0 / 3.0 * tan((b - a) / 4.0);
    dp_curve_to(p, xc + ca - h * sa, yc + sa + h * ca, xc + cb + h * sb, yc + sb - h * cb, xc + cb, yc + sb);
}

static void arc_in_direction(struct dpath *p, double xc, double yc, double r,
                             double amin, double amax, bool neg) {
    if (!isfinite(amax) || !isfinite(amin)) return;
    if (amax - amin > 2 * M_PI * 65536) {
        amax = fmod(amax - amin, 2 * M_PI);
        amin = fmod(amin, 2 * M_PI);
        amax += amin + 2 * M_PI * 65536;
    }
    if (amax - amin > M_PI) {
        double amid = amin + (amax - amin) / 2.0;
        if (!neg) { arc_in_direction(p, xc, yc, r, amin, amid, neg); arc_in_direction(p, xc, yc, r, amid, amax, neg); }
        else { arc_in_direction(p, xc, yc, r, amid, amax, neg); arc_in_direction(p, xc, yc, r, amin, amid, neg); }
    } else if (amax != amin) {
        int segs = (int)ceil(fabs(amax - amin) / arc_max_angle_for_tolerance(TOLERANCE / r));
        double step = (amax - amin) / segs;
        segs--;
        if (neg) { double t = amin; amin = amax; amax = t; step = -step; }
        dp_line_to(p, xc + r * cos(amin), yc + r * sin(amin));
        for (int i = 0; i < segs; i++, amin += step) arc_segment(p, xc, yc, r, amin, amin + step);
        arc_segment(p, xc, yc, r, amin, amax);
    } else {
        dp_line_to(p, xc + r * cos(amin), yc + r * sin(amin));
    }
}

void dp_arc(struct dpath *p, double cx, double cy, double r, double a1, double a2, bool neg) {
    if (!neg && a2 < a1) {
        a2 = fmod(a2 - a1, 2 * M_PI);
        if (a2 < 0) a2 += 2 * M_PI;
        a2 += a1;
    }
    arc_in_direction(p, cx, cy, r, neg ? a2 : a1, neg ? a1 : a2, neg);
}

static inline uint32_t lerp8x2(uint32_t a, uint8_t b) {
    uint32_t t = (a & 0x00ff00ffu) * b + 0x007f007fu;
    return ((t + ((t >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
}

static inline uint32_t lerp_add8x2(uint32_t a, uint32_t b) {
    uint32_t t = a + b;
    t |= 0x01000100u - ((t >> 8) & 0x00ff00ffu);
    return t & 0x00ff00ffu;
}

uint32_t dp_lerp8x4(uint32_t src, uint8_t a, uint32_t dst) {
    return lerp_add8x2(lerp8x2(src, a), lerp8x2(dst, (uint8_t)~a)) |
           (lerp_add8x2(lerp8x2(src >> 8, a), lerp8x2(dst >> 8, (uint8_t)~a)) << 8);
}

struct span_ctx {
    px_span_renderer_t base;
    unsigned char *mask;
    int stride, mask_x, mask_y;
    struct drect clip;
};

static px_status_t span_rows(void *closure, int y, int height,
                             const px_half_open_span_t *spans, unsigned num_spans) {
    struct span_ctx *ctx = closure;
    int y1 = y + height;
    if (!num_spans) return PX_STATUS_SUCCESS;
    if (y < ctx->clip.y0) y = ctx->clip.y0;
    if (y1 > ctx->clip.y1) y1 = ctx->clip.y1;
    if (y1 <= y) return PX_STATUS_SUCCESS;
    for (unsigned i = 0; i + 1 < num_spans; i++) {
        unsigned char cov = spans[i].coverage;
        if (!cov) continue;
        int x0 = spans[i].x, x1 = spans[i + 1].x;
        if (x0 < ctx->clip.x0) x0 = ctx->clip.x0;
        if (x1 > ctx->clip.x1) x1 = ctx->clip.x1;
        if (x1 <= x0) continue;
        for (int row = y; row < y1; row++)
            memset(ctx->mask + (size_t)(row - ctx->mask_y) * ctx->stride + (x0 - ctx->mask_x),
                   cov, (size_t)(x1 - x0));
    }
    return PX_STATUS_SUCCESS;
}

static bool path_is_rect_box(const struct dpath *p, int32_t *l, int32_t *t, int32_t *r, int32_t *b) {
    if (p->failed) return false;
    const struct dpath_op_entry *ops = p->ops;
    bool closed = p->count == 4 || (p->count == 5 &&
        (ops[4].op == DP_CLOSE || (ops[4].op == DP_LINE &&
            ops[4].p[0].x == ops[0].p[0].x && ops[4].p[0].y == ops[0].p[0].y)));
    if (!closed || ops[0].op != DP_MOVE || ops[1].op != DP_LINE ||
        ops[2].op != DP_LINE || ops[3].op != DP_LINE) return false;
    int32_t minx = ops[0].p[0].x, maxx = minx, miny = ops[0].p[0].y, maxy = miny;
    for (int i = 0; i < 4; i++) {
        struct dpoint a = ops[i].p[0], c = ops[(i + 1) & 3].p[0];
        if (a.x != c.x && a.y != c.y) return false;
        if (a.x < minx) minx = a.x;
        if (a.x > maxx) maxx = a.x;
        if (a.y < miny) miny = a.y;
        if (a.y > maxy) maxy = a.y;
    }
    if (minx == maxx || miny == maxy) return false;
    *l = minx; *t = miny; *r = maxx; *b = maxy;
    return true;
}

static void box_row_deltas(int32_t l, int32_t t, int32_t r, int32_t b, int y,
                           int *dl, int *du, int count, int x0) {
    int32_t top_y = t >> 8, bot_y = b >> 8;
    if (y < top_y || y > bot_y) return;
    int h = y == bot_y ? (b & 0xff) : 256;
    if (!h) return;
    if (y == top_y) h -= t & 0xff;
    if (!h) return;
    int fl = l & 0xff, fr = r & 0xff;
    int il = (int)((l >> 8) - x0), ir = (int)((r >> 8) - x0);
    if (il >= 0 && il < count) { dl[il] += (256 - fl) * h; du[il] += fl * h; }
    if (ir >= 0 && ir < count) { dl[ir] -= (256 - fr) * h; du[ir] -= fr * h; }
}

static void box_row_emit(const int *dl, const int *du, int width, int x0, int x1, unsigned char *dst) {
    int cov = 0, prev = 0, prev_x = INT_MIN, start = 0, sa = 0;
    for (int i = 0; i < width; i++) {
        int x = x0 + i;
        if (x != prev_x && cov != prev) {
            int c = cov >> 8, alpha = c - (c >> 8), at = prev_x - x0;
            if (at < 0) at = 0; else if (at > width) at = width;
            if (at > start) memset(dst + start, sa, (size_t)(at - start));
            start = at; sa = alpha; prev = cov;
        }
        cov += dl[i];
        if (cov != prev) {
            int c = cov >> 8, alpha = c - (c >> 8);
            if (i > start) memset(dst + start, sa, (size_t)(i - start));
            start = i; sa = alpha; prev = cov;
        }
        cov += du[i];
        prev_x = x + 1;
    }
    int c = cov >> 8, alpha = c - (c >> 8);
    if (width > start) memset(dst + start, (prev_x <= x1 || sa != alpha) ? sa : alpha, (size_t)(width - start));
}

static bool fill_boxes_mask(const cairo_boxes_t *boxes, struct drect clip,
                            unsigned char *mask, int stride, int mask_x, int mask_y) {
    int width = clip.x1 - clip.x0;
    if (width <= 0 || boxes->num_boxes == 0) return true;
    int32_t top = INT32_MAX, bot = INT32_MIN;
    for (const struct _cairo_boxes_chunk *ch = &boxes->chunks; ch; ch = ch->next) {
        for (int i = 0; i < ch->count; i++) {
            if (ch->base[i].p1.y < top) top = ch->base[i].p1.y;
            if (ch->base[i].p2.y > bot) bot = ch->base[i].p2.y;
        }
    }
    if (top > bot) return true;
    int *dl = dp_scratch_take((size_t)width * 2 * sizeof(int), NULL);
    if (!dl) return false;
    int *du = dl + width;
    for (int32_t y = top >> 8, by = bot >> 8; y <= by; y++) {
        if (y < clip.y0 || y >= clip.y1) continue;
        memset(dl, 0, (size_t)width * 2 * sizeof(int));
        for (const struct _cairo_boxes_chunk *ch = &boxes->chunks; ch; ch = ch->next) {
            for (int i = 0; i < ch->count; i++) {
                const cairo_box_t *b = &ch->base[i];
                box_row_deltas(b->p1.x, b->p1.y, b->p2.x, b->p2.y, y, dl, du, width, clip.x0);
            }
        }
        box_row_emit(dl, du, width, clip.x0, clip.x1,
                     mask + (size_t)(y - mask_y) * (size_t)stride + (size_t)(clip.x0 - mask_x));
    }
    dp_scratch_give(dl);
    return true;
}

static bool raster_polygon(const struct dp_polygon *poly, int cx0, int cy0, int cx1, int cy1,
                           struct drect clip, unsigned char *mask, int stride,
                           int mask_x, int mask_y, int antialias) {
    if (cx0 >= cx1 || cy0 >= cy1 || poly->count == 0) return true;
    px_scan_converter_t *conv = tor_create(cx0, cy0, cx1, cy1, PX_FILL_RULE_WINDING, antialias);
    if (!conv) return false;
    if (tor_add_edges(conv, (const px_edge_t *)poly->edges, poly->count) != PX_STATUS_SUCCESS) {
        conv->destroy(conv);
        return false;
    }
    struct span_ctx ctx = { .base = { .render_rows = span_rows },
        .mask = mask, .stride = stride, .mask_x = mask_x, .mask_y = mask_y, .clip = clip };
    px_status_t st = conv->generate(conv, &ctx.base);
    conv->destroy(conv);
    return st == PX_STATUS_SUCCESS;
}

bool dp_fill_mask(const struct dpath *path, struct drect clip,
                  unsigned char *mask, int stride, int mask_x, int mask_y, int antialias) {
    if (path->failed) return false;
    int32_t bl, bt, br, bb;
    if (antialias == PX_ANTIALIAS_GRAY && path_is_rect_box(path, &bl, &bt, &br, &bb)) {
        int32_t ll = (int32_t)clip.x0 * FIXED_ONE, lt = (int32_t)clip.y0 * FIXED_ONE;
        int32_t lr = (int32_t)clip.x1 * FIXED_ONE, lb = (int32_t)clip.y1 * FIXED_ONE;
        bl = i32_max(bl, ll); bt = i32_max(bt, lt);
        br = i32_min(br, lr); bb = i32_min(bb, lb);
        if (bl >= br || bt >= bb) return true;
        int bx0 = fixed_floor(bl), bx1 = fixed_ceil(br);
        if (bx0 < clip.x0) bx0 = clip.x0;
        if (bx1 > clip.x1) bx1 = clip.x1;
        cairo_box_t box = { { bl, bt }, { br, bb } };
        cairo_boxes_t single = { .num_boxes = 1, .chunks = { .base = &box, .count = 1 } };
        return fill_boxes_mask(&single, (struct drect){ bx0, clip.y0, bx1, clip.y1 },
                               mask, stride, mask_x, mask_y);
    }
    struct dp_polygon poly;
    dp_polygon_init(&poly);
    dp_polygon_set_limit(&poly, (px_box_t){ { clip.x0 * FIXED_ONE, clip.y0 * FIXED_ONE },
                                            { clip.x1 * FIXED_ONE, clip.y1 * FIXED_ONE } });
    struct filler f = { .polygon = &poly };
    for (int i = 0; i < path->count; i++) {
        const struct dpath_op_entry *op = &path->ops[i];
        if (op->op == DP_MOVE) filler_move_to(&f, op->p[0]);
        else if (op->op == DP_LINE) filler_line_to(&f, op->p[0]);
        else if (op->op == DP_CURVE) {
            px_point_t p1 = { op->p[0].x, op->p[0].y }, p2 = { op->p[1].x, op->p[1].y }, p3 = { op->p[2].x, op->p[2].y };
            filler_curve_to(&f, &p1, &p2, &p3);
        } else if (op->op == DP_CLOSE) filler_close(&f);
    }
    if (path->needs_move && path->has_current) filler_move_to(&f, path->current);
    filler_close(&f);
    bool ok = false;
    if (poly.status == PX_STATUS_SUCCESS) {
        int cx0 = clip.x0, cy0 = clip.y0, cx1 = clip.x1, cy1 = clip.y1;
        if (path->has_extents) {
            int bx0 = fixed_floor(path->min.x), by0 = fixed_floor(path->min.y);
            int bx1 = fixed_ceil(path->max.x), by1 = fixed_ceil(path->max.y);
            cx0 = i32_max(cx0, bx0); cy0 = i32_max(cy0, by0);
            cx1 = i32_min(cx1, bx1); cy1 = i32_min(cy1, by1);
        }
        ok = raster_polygon(&poly, cx0, cy0, cx1, cy1, clip, mask, stride, mask_x, mask_y, antialias);
    }
    dp_polygon_fini(&poly);
    return ok;
}

bool dp_stroke_mask(const struct dpath *path, double width, int cap, int join,
                    double miter_limit, struct drect clip,
                    unsigned char *mask, int stride, int mask_x, int mask_y, int antialias) {
    if (path->failed || !(width > 0.0)) return !path->failed;
    cairo_stroke_style_t style = {
        .line_width = width, .line_cap = cap, .line_join = join, .miter_limit = miter_limit
    };
    cairo_matrix_t id = { 1, 0, 0, 1, 0, 0 };
    if (antialias == PX_ANTIALIAS_GRAY && _cairo_path_fixed_stroke_is_rectilinear(path)) {
        cairo_boxes_t boxes;
        _cairo_boxes_init(&boxes);
        cairo_box_t lim = { { clip.x0 * FIXED_ONE, clip.y0 * FIXED_ONE },
                            { clip.x1 * FIXED_ONE, clip.y1 * FIXED_ONE } };
        _cairo_boxes_limit(&boxes, &lim, 1);
        if (_cairo_path_fixed_stroke_rectilinear_to_boxes(path, &style, &id, CAIRO_ANTIALIAS_GRAY, &boxes) == CAIRO_INT_STATUS_SUCCESS) {
            bool ok = boxes.status == CAIRO_STATUS_SUCCESS &&
                      fill_boxes_mask(&boxes, clip, mask, stride, mask_x, mask_y);
            _cairo_boxes_fini(&boxes);
            return ok;
        }
        _cairo_boxes_fini(&boxes);
    }
    struct dp_polygon poly;
    dp_polygon_init(&poly);
    dp_polygon_set_limit(&poly, (px_box_t){ { clip.x0 * FIXED_ONE, clip.y0 * FIXED_ONE },
                                            { clip.x1 * FIXED_ONE, clip.y1 * FIXED_ONE } });
    bool ok = false;
    if (_cairo_path_fixed_stroke_to_polygon(path, &style, &id, &id, TOLERANCE, &poly) == CAIRO_STATUS_SUCCESS &&
        poly.status == PX_STATUS_SUCCESS) {
        int cx0 = clip.x0, cy0 = clip.y0, cx1 = clip.x1, cy1 = clip.y1;
        int px0 = fixed_floor(poly.extents.p1.x), py0 = fixed_floor(poly.extents.p1.y);
        int px1 = fixed_ceil(poly.extents.p2.x), py1 = fixed_ceil(poly.extents.p2.y);
        cx0 = i32_max(cx0, px0); cy0 = i32_max(cy0, py0);
        cx1 = i32_min(cx1, px1); cy1 = i32_min(cy1, py1);
        ok = raster_polygon(&poly, cx0, cy0, cx1, cy1, clip, mask, stride, mask_x, mask_y, antialias);
    }
    dp_polygon_fini(&poly);
    return ok;
}

void dp_composite_mask(uint32_t *dst, int dst_stride, struct drect clip,
                       const uint32_t *mask, int mask_stride, int mask_w, int mask_h,
                       int mask_x, int mask_y, const struct dmatrix *m, double tx, double ty) {
    for (int v = 0; v < mask_h; v++) {
        double y = mask_y + v + 0.5;
        const uint32_t *mrow = mask + (size_t)v * (size_t)mask_stride;
        for (int u = 0; u < mask_w; u++) {
            uint32_t src = mrow[u];
            if (!(src >> 24)) continue;
            double x = mask_x + u + 0.5;
            int dx = (int)floor(m->xx * x + m->xy * y + m->x0 + tx - 0.5 + 1e-7);
            int dy = (int)floor(m->yx * x + m->yy * y + m->y0 + ty - 0.5 + 1e-7);
            if (dx < clip.x0 || dx >= clip.x1 || dy < clip.y0 || dy >= clip.y1) continue;
            uint32_t *p = &dst[(size_t)dy * dst_stride + dx];
            *p = dp_masked_over(*p, src, 255);
        }
    }
}

void dp_composite_over(uint32_t *dst, int stride, struct drect rect,
                       const unsigned char *mask, int mask_stride, int mask_x, int mask_y,
                       uint32_t color, int source_opaque) {
    for (int y = rect.y0; y < rect.y1; y++) {
        const unsigned char *m = mask + (size_t)(y - mask_y) * (size_t)mask_stride + (size_t)(rect.x0 - mask_x);
        uint32_t *row = dst + (size_t)y * (size_t)stride;
        if (source_opaque) {
            for (int x = rect.x0; x < rect.x1; x++, m++) {
                uint8_t cov = *m;
                if (!cov) continue;
                row[x] = cov == 0xff ? color : dp_lerp8x4(color, cov, row[x]);
            }
        } else {
            for (int x = rect.x0; x < rect.x1; x++, m++) {
                uint8_t cov = *m;
                if (cov) row[x] = dp_masked_over(row[x], color, cov);
            }
        }
    }
}

static bool mask_and_composite(uint32_t *dst, int stride, struct drect clip, const struct dpath *path,
                               bool is_stroke, double w, int cap, int join, uint32_t color, int opaque) {
    int span = clip.x1 - clip.x0, h = clip.y1 - clip.y0;
    if (path->failed || span <= 0 || h <= 0) return !path->failed;
    size_t bytes = (size_t)span * (size_t)h;
    unsigned char *mask = dp_scratch_take(bytes, NULL);
    if (!mask) return false;
    memset(mask, 0, bytes);
    bool ok = is_stroke ? dp_stroke_mask(path, w, cap, join, 10.0, clip, mask, span, clip.x0, clip.y0, PX_ANTIALIAS_GRAY)
                        : dp_fill_mask(path, clip, mask, span, clip.x0, clip.y0, PX_ANTIALIAS_GRAY);
    if (ok) dp_composite_over(dst, stride, clip, mask, span, clip.x0, clip.y0, color, opaque);
    dp_scratch_give(mask);
    return ok;
}

bool dp_fill_color(uint32_t *dst, int stride, struct drect clip, const struct dpath *path,
                   uint32_t color, int source_opaque) {
    return mask_and_composite(dst, stride, clip, path, false, 0.0, 0, 0, color, source_opaque);
}

bool dp_stroke_color(uint32_t *dst, int stride, struct drect clip, const struct dpath *path,
                     double width, int cap, int join, uint32_t color, int source_opaque) {
    return mask_and_composite(dst, stride, clip, path, true, width, cap, join, color, source_opaque);
}

struct dp_grad_stop { double offset, a, r, g, b; };

static inline uint8_t dp_dither_u8(double v, double n, int max_val) {
    int q = (int)floor(v + n);
    return q < 0 ? 0 : (q > max_val ? (uint8_t)max_val : (uint8_t)q);
}

static inline uint32_t dp_pack_dither(double a, double r, double g, double b, int x, int y) {
    double v = 0.06711056 * (double)x + 0.00583715 * (double)y;
    v = (v - floor(v)) * 52.9829189;
    double n = v - floor(v);
    uint8_t a8 = dp_dither_u8(a, n, 255);
    if (!a8) return 0;
    return ((uint32_t)a8 << 24) | ((uint32_t)dp_dither_u8(r, n, a8) << 16) |
           ((uint32_t)dp_dither_u8(g, n, a8) << 8) | dp_dither_u8(b, n, a8);
}

static bool dp_gradient_sample(const struct dp_grad_stop *s, int n, double t, int ext,
                               double *oa, double *or_, double *og, double *ob) {
    if (!isfinite(t)) return false;
    if (ext == DP_EXTEND_NONE) { if (t < 0.0 || t > 1.0) return false; }
    else if (ext == DP_EXTEND_REPEAT) t -= floor(t);
    else if (ext == DP_EXTEND_REFLECT) { double p = t - 2.0 * floor(0.5 * t); t = p > 1.0 ? 2.0 - p : p; }
    if (t < s[0].offset) { *oa = s[0].a; *or_ = s[0].r; *og = s[0].g; *ob = s[0].b; return true; }
    if (t >= s[n - 1].offset) { *oa = s[n - 1].a; *or_ = s[n - 1].r; *og = s[n - 1].g; *ob = s[n - 1].b; return true; }
    int i = 0;
    while (i + 1 < n && s[i + 1].offset <= t) i++;
    double u = (t - s[i].offset) / (s[i + 1].offset - s[i].offset), inv = 1.0 - u;
    *oa = s[i].a * inv + s[i + 1].a * u;
    *or_ = s[i].r * inv + s[i + 1].r * u;
    *og = s[i].g * inv + s[i + 1].g * u;
    *ob = s[i].b * inv + s[i + 1].b * u;
    return true;
}

void dp_paint_gradient(uint32_t *dst, int dst_stride, struct drect clip,
                       const struct dp_gradient *g, const struct dp_coverage *cov_in,
                       int dst_w, int dst_h, int ex, int ey, int ew, int eh) {
    (void)ex; (void)ey; (void)ew; (void)eh;
    if (!dst || !g || g->stop_count <= 0) return;
    int nstops = g->stop_count > DP_GRADIENT_STOPS ? DP_GRADIENT_STOPS : g->stop_count;
    struct drect area = clip;
    area.x0 = i32_max(area.x0, 0); area.y0 = i32_max(area.y0, 0);
    area.x1 = i32_min(area.x1, dst_w); area.y1 = i32_min(area.y1, dst_h);
    if (cov_in && cov_in->pixels) {
        if (area.x0 < cov_in->x) area.x0 = cov_in->x;
        if (area.y0 < cov_in->y) area.y0 = cov_in->y;
    }
    if (area.x0 >= area.x1 || area.y0 >= area.y1) return;

    struct dp_grad_stop stops[DP_GRADIENT_STOPS];
    for (int i = 0; i < nstops; i++) {
        uint32_t c = g->stops[i].rgba;
        double a = (double)(c & 0xffu), sc = a / 255.0;
        stops[i] = (struct dp_grad_stop){
            g->stops[i].offset, a,
            (double)((c >> 24) & 0xffu) * sc,
            (double)((c >> 16) & 0xffu) * sc,
            (double)((c >> 8) & 0xffu) * sc,
        };
    }
    for (int i = 1; i < nstops; i++) {
        struct dp_grad_stop key = stops[i];
        int j = i - 1;
        while (j >= 0 && stops[j].offset > key.offset) { stops[j + 1] = stops[j]; j--; }
        stops[j + 1] = key;
    }

    struct dp_pattern m = g->matrix;
    if (m.xx == 0.0 && m.xy == 0.0 && m.yx == 0.0 && m.yy == 0.0)
        m = (struct dp_pattern){ 1.0, 0.0, 0.0, 1.0, 0.0, 0.0 };

    if (!g->radial) {
        double gdx = g->p2x - g->p1x, gdy = g->p2y - g->p1y, len2 = gdx * gdx + gdy * gdy;
        double tx = 0.0, ty = 0.0, t0 = 0.0;
        if (len2 > 1e-18) {
            double ux = gdx / len2, uy = gdy / len2;
            tx = m.xx * ux + m.yx * uy;
            ty = m.xy * ux + m.yy * uy;
            t0 = (m.x0 - g->p1x) * ux + (m.y0 - g->p1y) * uy;
        }
        for (int y = area.y0; y < area.y1; y++) {
            uint32_t *row = dst + (size_t)y * (size_t)dst_stride;
            const unsigned char *mask = cov_in && cov_in->pixels ?
                cov_in->pixels + (size_t)(y - cov_in->y) * (size_t)cov_in->stride + (size_t)(area.x0 - cov_in->x) : NULL;
            double row_t = ty * ((double)y + 0.5) + t0 + tx * 0.5;
            for (int x = area.x0; x < area.x1; x++) {
                uint8_t cov = mask ? *mask++ : 0xffu;
                if (!cov) continue;
                double a, r, gr, b;
                if (!dp_gradient_sample(stops, nstops, row_t + tx * (double)x, g->extend, &a, &r, &gr, &b)) continue;
                uint32_t src = dp_pack_dither(a, r, gr, b, x, y);
                if (src) row[x] = dp_masked_over(row[x], src, cov);
            }
        }
        return;
    }

    double cdx = g->p2x - g->p1x, cdy = g->p2y - g->p1y, dr = g->r2 - g->r1;
    bool conc = cdx == 0.0 && cdy == 0.0 && g->r1 == 0.0 && g->r2 > 0.0;
    double inv_r2 = conc ? 1.0 / g->r2 : 0.0;
    double qa = cdx * cdx + cdy * cdy - dr * dr;
    for (int y = area.y0; y < area.y1; y++) {
        uint32_t *row = dst + (size_t)y * (size_t)dst_stride;
        const unsigned char *mask = cov_in && cov_in->pixels ?
            cov_in->pixels + (size_t)(y - cov_in->y) * (size_t)cov_in->stride + (size_t)(area.x0 - cov_in->x) : NULL;
        double bpx = m.xy * ((double)y + 0.5) + m.x0 - g->p1x + m.xx * 0.5;
        double bpy = m.yy * ((double)y + 0.5) + m.y0 - g->p1y + m.yx * 0.5;
        for (int x = area.x0; x < area.x1; x++) {
            uint8_t cov = mask ? *mask++ : 0xffu;
            if (!cov) continue;
            double px = bpx + m.xx * (double)x, py = bpy + m.yx * (double)x, t;
            if (conc) {
                t = sqrt(px * px + py * py) * inv_r2;
            } else {
                double qb = px * cdx + py * cdy + g->r1 * dr;
                double qc = px * px + py * py - g->r1 * g->r1;
                if (fabs(qa) < 1e-12) {
                    if (fabs(qb) < 1e-12) continue;
                    t = 0.5 * qc / qb;
                    if (g->r1 + t * dr < 0.0) continue;
                } else {
                    double disc = qb * qb - qa * qc;
                    if (disc < 0.0) continue;
                    double root = sqrt(disc), t1 = (qb + root) / qa, t2 = (qb - root) / qa;
                    bool v1 = g->r1 + t1 * dr >= 0.0, v2 = g->r1 + t2 * dr >= 0.0;
                    if (v1 && v2) t = t1 > t2 ? t1 : t2;
                    else if (v1) t = t1;
                    else if (v2) t = t2;
                    else continue;
                }
            }
            double a, r, gr, b;
            if (!dp_gradient_sample(stops, nstops, t, g->extend, &a, &r, &gr, &b)) continue;
            uint32_t src = dp_pack_dither(a, r, gr, b, x, y);
            if (src) row[x] = dp_masked_over(row[x], src, cov);
        }
    }
}
