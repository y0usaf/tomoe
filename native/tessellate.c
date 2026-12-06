/* SPDX-License-Identifier: LGPL-2.1-only OR MPL-1.1; derived from cairo cairo-bentley-ottmann-rectangular.c, see NOTICE */

#include "stroke.h"
#include <setjmp.h>

typedef struct _rectangle rectangle_t;
typedef struct _edge edge_t;

struct _edge {
    edge_t *next, *prev, *right;
    cairo_fixed_t x, top;
    int dir;
};

struct _rectangle {
    edge_t left, right;
    int32_t top, bottom;
};

typedef struct _sweep_line {
    rectangle_t **rectangles, **stop;
    edge_t head, tail, *insert, *cursor;
    int32_t current_y, last_y, insert_x;
    int stop_size;
    cairo_fill_rule_t fill_rule;
    cairo_boxes_t *boxes;
    jmp_buf unwind;
} sweep_line_t;

static inline int rect_cmp_start(const rectangle_t *a, const rectangle_t *b) { return a->top - b->top; }
static inline int rect_cmp_stop(const rectangle_t *a, const rectangle_t *b) { return a->bottom - b->bottom; }

static inline void pqueue_push(sweep_line_t *s, rectangle_t *r) {
    rectangle_t **el = s->stop;
    int i, parent;
    for (i = ++s->stop_size; i != 1 && rect_cmp_stop(r, el[parent = i >> 1]) < 0; i = parent)
        el[i] = el[parent];
    el[i] = r;
}

static inline void rectangle_pop_stop(sweep_line_t *s) {
    rectangle_t **el = s->stop, *tail = el[s->stop_size--];
    if (s->stop_size == 0) { el[1] = NULL; return; }
    int i, child;
    for (i = 1; (child = i << 1) <= s->stop_size; i = child) {
        if (child != s->stop_size && rect_cmp_stop(el[child + 1], el[child]) < 0) child++;
        if (rect_cmp_stop(el[child], tail) >= 0) break;
        el[i] = el[child];
    }
    el[i] = tail;
}

CAIRO_COMBSORT_DECLARE(_rectangle_sort, rectangle_t *, rect_cmp_start)

static void edge_end_box(sweep_line_t *s, edge_t *left, int32_t bot) {
    cairo_status_t status = CAIRO_STATUS_SUCCESS;
    if (likely(left->top < bot)) {
        cairo_box_t box = { { left->x, left->top }, { left->right->x, bot } };
        status = _cairo_boxes_add(s->boxes, CAIRO_ANTIALIAS_DEFAULT, &box);
    }
    if (unlikely(status)) longjmp(s->unwind, status);
    left->right = NULL;
}

static inline void edge_start_or_continue_box(sweep_line_t *s, edge_t *left, edge_t *right, int top) {
    if (left->right == right) return;
    if (left->right != NULL) {
        if (left->right->x == right->x) { left->right = right; return; }
        edge_end_box(s, left, top);
    }
    if (left->x != right->x) { left->top = top; left->right = right; }
}

static edge_t *merge_sorted_edges(edge_t *a, edge_t *b) {
    edge_t *head, *prev = a->prev;
    if (a->x <= b->x) { head = a; }
    else { b->prev = prev; head = b; goto start_b; }
    for (;;) {
        int32_t x = b->x;
        while (a && a->x <= x) { prev = a; a = a->next; }
        b->prev = prev; prev->next = b;
        if (!a) return head;
    start_b:
        x = a->x;
        while (b && b->x <= x) { prev = b; b = b->next; }
        a->prev = prev; prev->next = a;
        if (!b) return head;
    }
}

static edge_t *sort_edges(edge_t *list, unsigned level, edge_t **head_out) {
    edge_t *other = list->next;
    if (!other) { *head_out = list; return NULL; }
    edge_t *rem = other->next;
    if (list->x <= other->x) {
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

static void active_edges_insert(sweep_line_t *s) {
    int x = s->insert_x;
    edge_t *prev = s->cursor;
    if (prev->x > x) do { prev = prev->prev; } while (prev->x > x);
    else while (prev->next->x < x) prev = prev->next;
    edge_t *sorted = s->insert;
    sort_edges(sorted, UINT_MAX, &sorted);
    prev->next = merge_sorted_edges(prev->next, sorted);
    s->cursor = s->insert;
    s->insert = NULL;
    s->insert_x = INT_MAX;
}

static inline void active_edges_to_boxes(sweep_line_t *s) {
    int top = s->current_y;
    if (s->last_y == top) return;
    if (s->insert) active_edges_insert(s);
    edge_t *pos = s->head.next;
    if (pos == &s->tail) return;
    if (s->fill_rule == CAIRO_FILL_RULE_WINDING) {
        do {
            edge_t *left = pos, *right = left->next;
            int winding = left->dir;
            while (right->x == left->x) {
                if (right->right) {
                    assert(!left->right);
                    left->top = right->top;
                    left->right = right->right;
                    right->right = NULL;
                }
                winding += right->dir;
                right = right->next;
            }
            if (winding == 0) {
                if (left->right) edge_end_box(s, left, top);
                pos = right;
                continue;
            }
            for (;;) {
                if (unlikely(right->right)) edge_end_box(s, right, top);
                winding += right->dir;
                if (winding == 0 && right->x != right->next->x) break;
                right = right->next;
            }
            edge_start_or_continue_box(s, left, right, top);
            pos = right->next;
        } while (pos != &s->tail);
    } else {
        do {
            edge_t *right = pos->next;
            int count = 0;
            for (;;) {
                if (unlikely(right->right)) edge_end_box(s, right, top);
                if (++count & 1 && right->x != right->next->x) break;
                right = right->next;
            }
            edge_start_or_continue_box(s, pos, right, top);
            pos = right->next;
        } while (pos != &s->tail);
    }
    s->last_y = top;
}

static inline void sweep_line_delete_edge(sweep_line_t *s, edge_t *e) {
    if (e->right) {
        edge_t *next = e->next;
        if (next->x == e->x) { next->top = e->top; next->right = e->right; }
        else edge_end_box(s, e, s->current_y);
    }
    if (s->cursor == e) s->cursor = e->prev;
    e->prev->next = e->next;
    e->next->prev = e->prev;
}

static inline cairo_bool_t sweep_line_delete(sweep_line_t *s, rectangle_t *r) {
    cairo_bool_t upd = TRUE;
    if (s->fill_rule == CAIRO_FILL_RULE_WINDING && r->left.prev->dir == r->left.dir)
        upd = r->left.next != &r->right;
    sweep_line_delete_edge(s, &r->left);
    sweep_line_delete_edge(s, &r->right);
    rectangle_pop_stop(s);
    return upd;
}

static inline void sweep_line_insert(sweep_line_t *s, rectangle_t *r) {
    if (s->insert) s->insert->prev = &r->right;
    r->right.next = s->insert; r->right.prev = &r->left;
    r->left.next = &r->right; r->left.prev = NULL;
    s->insert = &r->left;
    if (r->left.x < s->insert_x) s->insert_x = r->left.x;
    pqueue_push(s, r);
}

static cairo_status_t tessellate_rectangular(rectangle_t **rects, int n,
                                             cairo_fill_rule_t fill_rule, cairo_boxes_t *boxes) {
    sweep_line_t s;
    rects[-2] = rects[-1] = rects[n] = NULL;
    s.rectangles = rects; s.stop = rects - 2; s.stop_size = 0;
    s.insert = NULL; s.insert_x = INT_MAX; s.cursor = &s.tail;
    s.head = (edge_t){ &s.tail, NULL, NULL, INT32_MIN, 0, 0 };
    s.tail = (edge_t){ NULL, &s.head, NULL, INT32_MAX, 0, 0 };
    s.current_y = s.last_y = INT32_MIN;
    s.fill_rule = fill_rule; s.boxes = boxes;

    cairo_status_t status = setjmp(s.unwind);
    if (status) return status;

    cairo_bool_t update = FALSE;
    rectangle_t *r = *s.rectangles++;
    do {
        if (r->top != s.current_y) {
            rectangle_t *stop;
            while ((stop = s.stop[1]) != NULL && stop->bottom < r->top) {
                if (stop->bottom != s.current_y) {
                    if (update) { active_edges_to_boxes(&s); update = FALSE; }
                    s.current_y = stop->bottom;
                }
                update |= sweep_line_delete(&s, stop);
            }
            if (update) { active_edges_to_boxes(&s); update = FALSE; }
            s.current_y = r->top;
        }
        do { sweep_line_insert(&s, r); } while ((r = *s.rectangles++) != NULL && s.current_y == r->top);
        update = TRUE;
    } while (r);

    while ((r = s.stop[1]) != NULL) {
        if (r->bottom != s.current_y) {
            if (update) { active_edges_to_boxes(&s); update = FALSE; }
            s.current_y = r->bottom;
        }
        update |= sweep_line_delete(&s, r);
    }
    return CAIRO_STATUS_SUCCESS;
}

cairo_status_t _cairo_bentley_ottmann_tessellate_boxes(const cairo_boxes_t *in,
                                                       cairo_fill_rule_t fill_rule,
                                                       cairo_boxes_t *out) {
    if (unlikely(in->num_boxes == 0)) { _cairo_boxes_clear(out); return CAIRO_STATUS_SUCCESS; }
    if (in->num_boxes == 1) {
        cairo_box_t box = in->chunks.base[0];
        if (box.p1.x > box.p2.x) { cairo_fixed_t t = box.p1.x; box.p1.x = box.p2.x; box.p2.x = t; }
        if (in == out) {
            in->chunks.base[0] = box;
        } else {
            _cairo_boxes_clear(out);
            cairo_status_t st = _cairo_boxes_add(out, CAIRO_ANTIALIAS_DEFAULT, &box);
            assert(st == CAIRO_STATUS_SUCCESS);
        }
        return CAIRO_STATUS_SUCCESS;
    }

    rectangle_t stack_rects[CAIRO_STACK_ARRAY_LENGTH(rectangle_t)];
    rectangle_t *stack_ptrs[ARRAY_LENGTH(stack_rects) + 3];
    rectangle_t *stack_chain[CAIRO_STACK_ARRAY_LENGTH(rectangle_t *)];
    rectangle_t **chain = NULL;

    int y_min = INT_MAX, y_max = INT_MIN;
    for (const struct _cairo_boxes_chunk *ch = &in->chunks; ch; ch = ch->next) {
        for (int i = 0; i < ch->count; i++) {
            if (ch->base[i].p1.y < y_min) y_min = ch->base[i].p1.y;
            if (ch->base[i].p1.y > y_max) y_max = ch->base[i].p1.y;
        }
    }
    y_min = _cairo_fixed_integer_floor(y_min);
    y_max = _cairo_fixed_integer_floor(y_max) + 1 - y_min;

    if (y_max < in->num_boxes) {
        chain = stack_chain;
        if (y_max > ARRAY_LENGTH(stack_chain)) {
            chain = _cairo_malloc_ab(y_max, sizeof(rectangle_t *));
            if (unlikely(!chain)) return _cairo_error(CAIRO_STATUS_NO_MEMORY);
        }
        memset(chain, 0, (size_t)y_max * sizeof(rectangle_t *));
    }

    rectangle_t *rects = stack_rects, **ptrs = stack_ptrs;
    if (in->num_boxes > ARRAY_LENGTH(stack_rects)) {
        rects = _cairo_malloc_ab_plus_c(in->num_boxes, sizeof(rectangle_t) + sizeof(rectangle_t *),
                                        3 * sizeof(rectangle_t *));
        if (unlikely(!rects)) {
            if (chain != stack_chain) free(chain);
            return _cairo_error(CAIRO_STATUS_NO_MEMORY);
        }
        ptrs = (rectangle_t **)(rects + in->num_boxes);
    }

    int j = 0;
    for (const struct _cairo_boxes_chunk *ch = &in->chunks; ch; ch = ch->next) {
        for (int i = 0; i < ch->count; i++) {
            const cairo_box_t *b = &ch->base[i];
            if (b->p1.x < b->p2.x) {
                rects[j].left.x = b->p1.x; rects[j].left.dir = 1;
                rects[j].right.x = b->p2.x; rects[j].right.dir = -1;
            } else {
                rects[j].right.x = b->p1.x; rects[j].right.dir = 1;
                rects[j].left.x = b->p2.x; rects[j].left.dir = -1;
            }
            rects[j].left.right = rects[j].right.right = NULL;
            rects[j].top = b->p1.y; rects[j].bottom = b->p2.y;
            if (chain) {
                int h = _cairo_fixed_integer_floor(b->p1.y) - y_min;
                rects[j].left.next = (edge_t *)chain[h];
                chain[h] = &rects[j];
            } else {
                ptrs[j + 2] = &rects[j];
            }
            j++;
        }
    }

    if (chain) {
        j = 2;
        for (int y = 0; y < y_max; y++) {
            int start = j;
            for (rectangle_t *r = chain[y]; r; r = (rectangle_t *)r->left.next) ptrs[j++] = r;
            if (j > start + 1) _rectangle_sort(ptrs + start, j - start);
        }
        if (chain != stack_chain) free(chain);
        j -= 2;
    } else {
        _rectangle_sort(ptrs + 2, j);
    }

    _cairo_boxes_clear(out);
    cairo_status_t status = tessellate_rectangular(ptrs + 2, j, fill_rule, out);
    if (rects != stack_rects) free(rects);
    return status;
}
