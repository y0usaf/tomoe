#ifndef TOMOE_REGION_H
#define TOMOE_REGION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct rect { int32_t x1, y1, x2, y2; };

struct region {
    struct rect extents;
    struct rect *rects;
    int count, capacity;
};

enum region_overlap { REGION_OUT, REGION_IN, REGION_PART };

void region_release(struct rect *rects, int capacity);
static inline void region_init(struct region *r) { *r = (struct region){ { 0, 0, 0, 0 }, NULL, 0, 0 }; }
static inline void region_init_rect(struct region *r, int x, int y, uint32_t w, uint32_t h) {
    int32_t x1 = x, y1 = y, x2 = (int32_t)((uint32_t)x + w), y2 = (int32_t)((uint32_t)y + h);
    region_init(r);
    if (x1 < x2 && y1 < y2) { r->extents = (struct rect){ x1, y1, x2, y2 }; r->count = 1; }
}
static inline void region_fini(struct region *r) {
    if (r->rects) region_release(r->rects, r->capacity);
    region_init(r);
}
static inline void region_clear(struct region *r) { r->count = 0; r->extents = (struct rect){ 0, 0, 0, 0 }; }
static inline bool region_empty(const struct region *r) { return !r->count; }
static inline bool region_not_empty(const struct region *r) { return r->count != 0; }
static inline struct rect *region_extents(const struct region *r) { return (struct rect *)&r->extents; }
static inline struct rect *region_rectangles(const struct region *r, int *n) {
    if (n) *n = r->count;
    return (struct rect *)(r->count > 1 ? r->rects : &r->extents);
}

void region_init_rects(struct region *region, const struct rect *rects, int count);
void region_copy(struct region *dst, const struct region *src);
bool region_contains_point(const struct region *region, int x, int y, struct rect *box);
enum region_overlap region_contains_rectangle_multi(const struct region *region, const struct rect *rect);
static inline enum region_overlap region_contains_rectangle(const struct region *r, const struct rect *b) {
    if (!r->count || r->extents.x2 <= b->x1 || b->x2 <= r->extents.x1 ||
            r->extents.y2 <= b->y1 || b->y2 <= r->extents.y1) return REGION_OUT;
    if (r->count == 1)
        return r->extents.x1 <= b->x1 && r->extents.y1 <= b->y1 &&
            r->extents.x2 >= b->x2 && r->extents.y2 >= b->y2 ? REGION_IN : REGION_PART;
    return region_contains_rectangle_multi(r, b);
}
void region_intersect(struct region *dst, const struct region *a, const struct region *b);
void region_intersect_rect(struct region *dst, const struct region *src,
    int x, int y, uint32_t width, uint32_t height);
void region_union(struct region *dst, const struct region *a, const struct region *b);
void region_union_rect(struct region *dst, const struct region *src,
    int x, int y, uint32_t width, uint32_t height);
void region_subtract(struct region *dst, const struct region *a, const struct region *b);
void region_translate(struct region *region, int x, int y);
#endif
