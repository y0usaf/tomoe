/* SPDX-License-Identifier: LGPL-2.1-only OR MPL-1.1; derived from cairo cairo-path-stroke-polygon.c, see NOTICE */

#define _DEFAULT_SOURCE
#include "stroke.h"

struct stroker {
    cairo_stroke_style_t style;
    cairo_contour_t cw, ccw;
    cairo_polygon_t *polygon;
    const cairo_matrix_t *ctm, *ctm_inverse;
    double tolerance, spline_cusp_tolerance, half_line_width;
    cairo_bool_t ctm_det_positive, has_initial_sub_path, has_current_face, has_first_face, has_bounds;
    cairo_pen_t pen;
    cairo_point_t first_point;
    cairo_stroke_face_t current_face, first_face;
    cairo_box_t bounds;
};

static inline void translate_point(cairo_point_t *p, const cairo_point_t *off) {
    p->x += off->x; p->y += off->y;
}

static inline int slope_compare_sgn(double dx1, double dy1, double dx2, double dy2) {
    double c = dx1 * dy2 - dx2 * dy1;
    return c > 0 ? 1 : (c < 0 ? -1 : 0);
}

static inline int join_is_clockwise(const cairo_stroke_face_t *in, const cairo_stroke_face_t *out) {
    return _cairo_slope_compare(&in->dev_vector, &out->dev_vector) < 0;
}

static void add_fan(struct stroker *s, const cairo_slope_t *in_v, const cairo_slope_t *out_v,
                    const cairo_point_t *mid, cairo_bool_t cw, cairo_contour_t *c) {
    if (s->has_bounds && !_cairo_box_contains_point(&s->bounds, mid)) return;
    cairo_pen_t *pen = &s->pen;
    assert(pen->num_vertices);
    int start, stop;
    if (cw) _cairo_pen_find_active_cw_vertices(pen, in_v, out_v, &start, &stop);
    else _cairo_pen_find_active_ccw_vertices(pen, in_v, out_v, &start, &stop);
    while (start != stop) {
        cairo_point_t p = *mid;
        translate_point(&p, &pen->vertices[start].point);
        _cairo_contour_add_point(c, &p);
        if (cw) { if (++start == pen->num_vertices) start = 0; }
        else { if (start-- == 0) start += pen->num_vertices; }
    }
}

static void inner_join(struct stroker *s, const cairo_stroke_face_t *in,
                       const cairo_stroke_face_t *out, int cw, int is_close) {
    cairo_contour_t *inner = cw ? &s->ccw : &s->cw;
    const cairo_point_t *outpt = cw ? &out->ccw : &out->cw;
    _cairo_contour_add_point(inner, &in->point);
    _cairo_contour_add_point(inner, outpt);
    if (is_close) *_cairo_contour_first_point(inner) = *_cairo_contour_last_point(inner);
}

static void outer_join(struct stroker *s, const cairo_stroke_face_t *in,
                       const cairo_stroke_face_t *out, int cw, int is_close) {
    if (in->cw.x == out->cw.x && in->cw.y == out->cw.y &&
        in->ccw.x == out->ccw.x && in->ccw.y == out->ccw.y) return;
    const cairo_point_t *inpt = cw ? &in->cw : &in->ccw;
    const cairo_point_t *outpt = cw ? &out->cw : &out->ccw;
    cairo_contour_t *outer = cw ? &s->cw : &s->ccw;

    switch (s->style.line_join) {
    case CAIRO_LINE_JOIN_ROUND:
        if ((in->dev_slope.x * out->dev_slope.x + in->dev_slope.y * out->dev_slope.y) < s->spline_cusp_tolerance)
            add_fan(s, &in->dev_vector, &out->dev_vector, &in->point, cw, outer);
        break;
    case CAIRO_LINE_JOIN_MITER:
    default: {
        double dot = in->dev_slope.x * out->dev_slope.x + in->dev_slope.y * out->dev_slope.y;
        double ml = s->style.miter_limit;
        if (2 <= ml * ml * (1 + dot)) {
            double x1 = _cairo_fixed_to_double(inpt->x), y1 = _cairo_fixed_to_double(inpt->y);
            double x2 = _cairo_fixed_to_double(outpt->x), y2 = _cairo_fixed_to_double(outpt->y);
            double dx1 = in->dev_slope.x, dy1 = in->dev_slope.y;
            double dx2 = out->dev_slope.x, dy2 = out->dev_slope.y;
            double my = ((x2 - x1) * dy1 * dy2 - y2 * dx2 * dy1 + y1 * dx1 * dy2) / (dx1 * dy2 - dx2 * dy1);
            double mx = fabs(dy1) >= fabs(dy2) ? (my - y1) * dx1 / dy1 + x1 : (my - y2) * dx2 / dy2 + x2;
            double ix = _cairo_fixed_to_double(in->point.x), iy = _cairo_fixed_to_double(in->point.y);
            double mdx = mx - ix, mdy = my - iy;
            if (slope_compare_sgn(x1 - ix, y1 - iy, mdx, mdy) !=
                slope_compare_sgn(x2 - ix, y2 - iy, mdx, mdy)) {
                cairo_point_t p = { _cairo_fixed_from_double(mx), _cairo_fixed_from_double(my) };
                *_cairo_contour_last_point(outer) = p;
                if (is_close) *_cairo_contour_first_point(outer) = p;
                return;
            }
        }
        break;
    }
    case CAIRO_LINE_JOIN_BEVEL:
        break;
    }
    _cairo_contour_add_point(outer, outpt);
}

static void add_cap(struct stroker *s, const cairo_stroke_face_t *f, cairo_contour_t *c) {
    if (s->style.line_cap == CAIRO_LINE_CAP_ROUND) {
        cairo_slope_t slope = { -f->dev_vector.dx, -f->dev_vector.dy };
        add_fan(s, &f->dev_vector, &slope, &f->point, FALSE, c);
    } else if (s->style.line_cap == CAIRO_LINE_CAP_SQUARE) {
        double dx = f->usr_vector.x * s->half_line_width, dy = f->usr_vector.y * s->half_line_width;
        cairo_matrix_transform_distance(s->ctm, &dx, &dy);
        cairo_fixed_t fdx = _cairo_fixed_from_double(dx), fdy = _cairo_fixed_from_double(dy);
        cairo_point_t p1 = { f->ccw.x + fdx, f->ccw.y + fdy };
        cairo_point_t p2 = { f->cw.x + fdx, f->cw.y + fdy };
        _cairo_contour_add_point(c, &p1);
        _cairo_contour_add_point(c, &p2);
    }
    _cairo_contour_add_point(c, &f->cw);
}

static void reverse_face(cairo_stroke_face_t *f) {
    f->usr_vector.x = -f->usr_vector.x; f->usr_vector.y = -f->usr_vector.y;
    f->dev_vector.dx = -f->dev_vector.dx; f->dev_vector.dy = -f->dev_vector.dy;
    cairo_point_t t = f->cw; f->cw = f->ccw; f->ccw = t;
}

static void add_leading_cap(struct stroker *s, const cairo_stroke_face_t *face, cairo_contour_t *c) {
    cairo_stroke_face_t rev = *face;
    reverse_face(&rev);
    add_cap(s, &rev, c);
}

static inline double normalize_slope(double *dx, double *dy) {
    double dx0 = *dx, dy0 = *dy;
    assert(dx0 != 0.0 || dy0 != 0.0);
    if (dx0 == 0.0) { *dx = 0.0; *dy = dy0 > 0.0 ? 1.0 : -1.0; return fabs(dy0); }
    if (dy0 == 0.0) { *dy = 0.0; *dx = dx0 > 0.0 ? 1.0 : -1.0; return fabs(dx0); }
    double mag = hypot(dx0, dy0);
    *dx = dx0 / mag; *dy = dy0 / mag;
    return mag;
}

static void compute_face(const cairo_point_t *pt, const cairo_slope_t *dev_slope,
                         struct stroker *s, cairo_stroke_face_t *f) {
    double sx = _cairo_fixed_to_double(dev_slope->dx), sy = _cairo_fixed_to_double(dev_slope->dy);
    f->length = normalize_slope(&sx, &sy);
    f->dev_slope.x = sx; f->dev_slope.y = sy;
    double fdx, fdy;
    if (!_cairo_matrix_is_identity(s->ctm_inverse)) {
        cairo_matrix_transform_distance(s->ctm_inverse, &sx, &sy);
        normalize_slope(&sx, &sy);
        double sign = s->ctm_det_positive ? 1.0 : -1.0;
        fdx = -sign * sy * s->half_line_width;
        fdy = sign * sx * s->half_line_width;
        cairo_matrix_transform_distance(s->ctm, &fdx, &fdy);
    } else {
        fdx = -sy * s->half_line_width;
        fdy = sx * s->half_line_width;
    }
    cairo_point_t off = { _cairo_fixed_from_double(fdx), _cairo_fixed_from_double(fdy) };
    f->ccw = (cairo_point_t){ pt->x + off.x, pt->y + off.y };
    f->cw = (cairo_point_t){ pt->x - off.x, pt->y - off.y };
    f->point = *pt;
    f->usr_vector.x = sx; f->usr_vector.y = sy;
    f->dev_vector = *dev_slope;
}

static void add_caps(struct stroker *s) {
    if (s->has_initial_sub_path && !s->has_first_face && !s->has_current_face &&
        s->style.line_cap == CAIRO_LINE_CAP_ROUND) {
        cairo_slope_t slope = { CAIRO_FIXED_ONE, 0 };
        cairo_stroke_face_t face;
        compute_face(&s->first_point, &slope, s, &face);
        add_leading_cap(s, &face, &s->ccw);
        add_cap(s, &face, &s->ccw);
        _cairo_contour_add_point(&s->ccw, _cairo_contour_first_point(&s->ccw));
        _cairo_polygon_add_contour(s->polygon, &s->ccw);
        _cairo_contour_reset(&s->ccw);
        return;
    }
    if (s->has_current_face) add_cap(s, &s->current_face, &s->ccw);
    _cairo_polygon_add_contour(s->polygon, &s->ccw);
    _cairo_contour_reset(&s->ccw);
    if (s->has_first_face) {
        _cairo_contour_add_point(&s->ccw, &s->first_face.cw);
        add_leading_cap(s, &s->first_face, &s->ccw);
        _cairo_polygon_add_contour(s->polygon, &s->ccw);
        _cairo_contour_reset(&s->ccw);
    }
    _cairo_polygon_add_contour(s->polygon, &s->cw);
    _cairo_contour_reset(&s->cw);
}

static cairo_status_t move_to(void *closure, const cairo_point_t *pt) {
    struct stroker *s = closure;
    add_caps(s);
    s->has_first_face = s->has_current_face = s->has_initial_sub_path = FALSE;
    s->first_point = s->current_face.point = *pt;
    return CAIRO_STATUS_SUCCESS;
}

static void join_or_start(struct stroker *s, const cairo_stroke_face_t *face, int check_nonzero) {
    if (s->has_current_face) {
        int cmp = _cairo_slope_compare(&s->current_face.dev_vector, &face->dev_vector);
        if (!check_nonzero || cmp) {
            int cw = cmp < 0;
            outer_join(s, &s->current_face, face, cw, 0);
            inner_join(s, &s->current_face, face, cw, 0);
        }
    } else {
        if (!s->has_first_face) { s->first_face = *face; s->has_first_face = TRUE; }
        s->has_current_face = TRUE;
        _cairo_contour_add_point(&s->cw, &face->cw);
        _cairo_contour_add_point(&s->ccw, &face->ccw);
    }
}

static cairo_status_t line_to(void *closure, const cairo_point_t *pt) {
    struct stroker *s = closure;
    cairo_point_t *p1 = &s->current_face.point;
    s->has_initial_sub_path = TRUE;
    if (p1->x == pt->x && p1->y == pt->y) return CAIRO_STATUS_SUCCESS;
    cairo_slope_t slope;
    cairo_stroke_face_t start;
    _cairo_slope_init(&slope, p1, pt);
    compute_face(p1, &slope, s, &start);
    join_or_start(s, &start, 1);
    s->current_face = start;
    s->current_face.point = *pt;
    s->current_face.ccw.x += slope.dx; s->current_face.ccw.y += slope.dy;
    s->current_face.cw.x += slope.dx; s->current_face.cw.y += slope.dy;
    _cairo_contour_add_point(&s->cw, &s->current_face.cw);
    _cairo_contour_add_point(&s->ccw, &s->current_face.ccw);
    return CAIRO_STATUS_SUCCESS;
}

static cairo_status_t spline_to(void *closure, const cairo_point_t *pt, const cairo_slope_t *tan) {
    struct stroker *s = closure;
    cairo_stroke_face_t face;
    if ((tan->dx | tan->dy) == 0) {
        face = s->current_face;
        reverse_face(&face);
        int cw = join_is_clockwise(&s->current_face, &face);
        add_fan(s, &s->current_face.dev_vector, &face.dev_vector, &s->current_face.point, cw, cw ? &s->cw : &s->ccw);
    } else {
        compute_face(pt, tan, s, &face);
        if ((face.dev_slope.x * s->current_face.dev_slope.x +
             face.dev_slope.y * s->current_face.dev_slope.y) < s->spline_cusp_tolerance) {
            int cw = join_is_clockwise(&s->current_face, &face);
            s->current_face.cw.x += face.point.x - s->current_face.point.x;
            s->current_face.cw.y += face.point.y - s->current_face.point.y;
            _cairo_contour_add_point(&s->cw, &s->current_face.cw);
            s->current_face.ccw.x += face.point.x - s->current_face.point.x;
            s->current_face.ccw.y += face.point.y - s->current_face.point.y;
            _cairo_contour_add_point(&s->ccw, &s->current_face.ccw);
            add_fan(s, &s->current_face.dev_vector, &face.dev_vector, &s->current_face.point, cw, cw ? &s->cw : &s->ccw);
        }
        _cairo_contour_add_point(&s->cw, &face.cw);
        _cairo_contour_add_point(&s->ccw, &face.ccw);
    }
    s->current_face = face;
    return CAIRO_STATUS_SUCCESS;
}

static cairo_status_t curve_to(void *closure, const cairo_point_t *b, const cairo_point_t *c, const cairo_point_t *d) {
    struct stroker *s = closure;
    cairo_spline_t spline;
    if ((s->has_bounds && !_cairo_spline_intersects(&s->current_face.point, b, c, d, &s->bounds)) ||
        !_cairo_spline_init(&spline, spline_to, s, &s->current_face.point, b, c, d))
        return line_to(closure, d);
    cairo_stroke_face_t face;
    compute_face(&s->current_face.point, &spline.initial_slope, s, &face);
    join_or_start(s, &face, 0);
    s->current_face = face;
    return _cairo_spline_decompose(&spline, s->tolerance);
}

static cairo_status_t close_path(void *closure) {
    struct stroker *s = closure;
    cairo_status_t st = line_to(s, &s->first_point);
    if (unlikely(st)) return st;
    if (s->has_first_face && s->has_current_face) {
        int cw = join_is_clockwise(&s->current_face, &s->first_face);
        outer_join(s, &s->current_face, &s->first_face, cw, 1);
        inner_join(s, &s->current_face, &s->first_face, cw, 1);
        _cairo_polygon_add_contour(s->polygon, &s->cw);
        _cairo_polygon_add_contour(s->polygon, &s->ccw);
        _cairo_contour_reset(&s->cw);
        _cairo_contour_reset(&s->ccw);
    } else {
        add_caps(s);
    }
    s->has_initial_sub_path = s->has_first_face = s->has_current_face = FALSE;
    return CAIRO_STATUS_SUCCESS;
}

cairo_status_t _cairo_path_fixed_stroke_to_polygon(const cairo_path_fixed_t *path,
                                                   const cairo_stroke_style_t *style,
                                                   const cairo_matrix_t *ctm,
                                                   const cairo_matrix_t *ctm_inverse,
                                                   double tolerance,
                                                   cairo_polygon_t *polygon) {
    if (style->num_dashes)
        return _cairo_path_fixed_stroke_dashed_to_polygon(path, style, ctm, ctm_inverse, tolerance, polygon);
    struct stroker s = {
        .style = *style, .polygon = polygon, .ctm = ctm, .ctm_inverse = ctm_inverse,
        .tolerance = tolerance, .half_line_width = style->line_width / 2.0,
        .ctm_det_positive = _cairo_matrix_compute_determinant(ctm) >= 0.0,
        .has_bounds = polygon->num_limits,
    };
    if (s.has_bounds) {
        s.bounds = polygon->limits[0];
        for (int i = 1; i < polygon->num_limits; i++) _cairo_box_add_box(&s.bounds, &polygon->limits[i]);
        double dx, dy;
        _cairo_stroke_style_max_distance_from_path(style, path, ctm, &dx, &dy);
        cairo_fixed_t fdx = _cairo_fixed_from_double(dx), fdy = _cairo_fixed_from_double(dy);
        s.bounds.p1.x -= fdx; s.bounds.p2.x += fdx;
        s.bounds.p1.y -= fdy; s.bounds.p2.y += fdy;
    }
    double shlw = hypot(s.half_line_width * ctm->xx, s.half_line_width * ctm->yx);
    if (shlw <= tolerance) {
        s.spline_cusp_tolerance = -1.0;
    } else {
        double t = 1.0 - tolerance / shlw;
        s.spline_cusp_tolerance = 2.0 * t * t - 1.0;
    }
    if (path->has_curve_to || style->line_join == CAIRO_LINE_JOIN_ROUND || style->line_cap == CAIRO_LINE_CAP_ROUND) {
        cairo_status_t st = _cairo_pen_init(&s.pen, s.half_line_width, tolerance, ctm);
        if (unlikely(st)) return st;
        if (s.pen.num_vertices <= 1) return CAIRO_STATUS_SUCCESS;
    }
    _cairo_contour_init(&s.cw, 1);
    _cairo_contour_init(&s.ccw, -1);
    cairo_status_t st = _cairo_path_fixed_interpret(path, move_to, line_to, curve_to, close_path, &s);
    if (likely(st == CAIRO_STATUS_SUCCESS)) add_caps(&s);
    _cairo_contour_fini(&s.cw);
    _cairo_contour_fini(&s.ccw);
    if (s.pen.num_vertices) _cairo_pen_fini(&s.pen);
    return st;
}
