#include "region.h"
#include <stdlib.h>
#include <string.h>

#define REGION_MIN INT32_MIN
#define REGION_MAX INT32_MAX
#define POOL_CLASSES 7
#define POOL_RECTS 2048
#define SCRATCH_RECTS 256

struct build { struct rect *rects; int count, capacity; };
static struct rect pool[POOL_RECTS], *pool_free[POOL_CLASSES], scratch_rects[SCRATCH_RECTS];
static size_t pool_used;
static struct build scratch = { scratch_rects, 0, SCRATCH_RECTS };

static inline int pool_class(int n) { return n <= 4 ? 0 : 30 - __builtin_clz((unsigned)(n - 1)); }
static inline bool pooled(const struct rect *r) {
    return (uintptr_t)r >= (uintptr_t)pool && (uintptr_t)r < (uintptr_t)(pool + POOL_RECTS);
}
static struct rect *rects_take(int count, int *capacity) {
    int cls = pool_class(count);
    if (cls < POOL_CLASSES) {
        int size = 4 << cls;
        struct rect *rects = pool_free[cls];
        if (rects) memcpy(&pool_free[cls], rects, sizeof(rects));
        else if (pool_used + (size_t)size <= POOL_RECTS) { rects = pool + pool_used; pool_used += (size_t)size; }
        if (rects) { *capacity = size; return rects; }
        count = size;
    }
    struct rect *rects = malloc((size_t)count * sizeof(*rects));
    *capacity = rects ? count : 0;
    return rects;
}
void region_release(struct rect *rects, int capacity) {
    if (!rects) return;
    if (!pooled(rects)) { free(rects); return; }
    int cls = pool_class(capacity);
    memcpy(rects, &pool_free[cls], sizeof(pool_free[cls]));
    pool_free[cls] = rects;
}

static inline const struct rect *region_rects(const struct region *r) { return r->count > 1 ? r->rects : &r->extents; }
static inline bool rect_disjoint(const struct rect *a, const struct rect *b) {
    return a->x2 <= b->x1 || b->x2 <= a->x1 || a->y2 <= b->y1 || b->y2 <= a->y1;
}
static inline bool rect_contains(const struct rect *o, const struct rect *i) {
    return o->x1 <= i->x1 && o->y1 <= i->y1 && o->x2 >= i->x2 && o->y2 >= i->y2;
}
static inline struct rect rect_union_box(struct rect a, struct rect b) {
    return (struct rect){ a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1,
        a.x2 > b.x2 ? a.x2 : b.x2, a.y2 > b.y2 ? a.y2 : b.y2 };
}

static bool build_grow(struct build *b, int need) {
    int cap = b->capacity;
    while (cap < need) cap *= 2;
    bool fixed = b->rects == scratch_rects;
    struct rect *r = fixed ? malloc((size_t)cap * sizeof(*r)) : realloc(b->rects, (size_t)cap * sizeof(*r));
    if (!r) return false;
    if (fixed) memcpy(r, scratch_rects, (size_t)b->count * sizeof(*r));
    b->rects = r; b->capacity = cap;
    return true;
}
static inline bool build_push(struct build *b, int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
    if (b->count == b->capacity && !build_grow(b, b->count + 1)) return false;
    b->rects[b->count++] = (struct rect){ x1, y1, x2, y2 };
    return true;
}
static bool build_copy(struct build *b, const struct rect *first, const struct rect *last) {
    int n = (int)(last - first);
    if (n <= 0) return true;
    if (b->count + n > b->capacity && !build_grow(b, b->count + n)) return false;
    memcpy(b->rects + b->count, first, (size_t)n * sizeof(*first));
    b->count += n;
    return true;
}
static bool build_clipped(struct build *b, const struct rect *first, const struct rect *last,
        int32_t y1, int32_t y2) {
    int n = (int)(last - first);
    if (n <= 0 || y1 >= y2) return true;
    if (b->count + n > b->capacity && !build_grow(b, b->count + n)) return false;
    struct rect *out = b->rects + b->count;
    for (int i = 0; i < n; i++) out[i] = (struct rect){ first[i].x1, y1, first[i].x2, y2 };
    b->count += n;
    return true;
}
static bool build_union(struct build *b, const struct rect *first, const struct rect *last,
        const struct rect *other, const struct rect *other_last, int32_t y1, int32_t y2) {
    const struct rect *seed = first->x1 < other->x1 ? first++ : other++;
    int32_t x1 = seed->x1, x2 = seed->x2;
    while (first != last || other != other_last) {
        const struct rect *next = other == other_last ? first++ :
            first == last ? other++ : (first->x1 < other->x1 ? first++ : other++);
        if (next->x1 <= x2) { if (next->x2 > x2) x2 = next->x2; }
        else { if (!build_push(b, x1, y1, x2, y2)) return false; x1 = next->x1; x2 = next->x2; }
    }
    return build_push(b, x1, y1, x2, y2);
}
static bool build_intersect(struct build *b, const struct rect *first, const struct rect *last,
        const struct rect *other, const struct rect *other_last, int32_t y1, int32_t y2) {
    do {
        int32_t x1 = first->x1 > other->x1 ? first->x1 : other->x1;
        int32_t x2 = first->x2 < other->x2 ? first->x2 : other->x2;
        if (x1 < x2 && !build_push(b, x1, y1, x2, y2)) return false;
        if (first->x2 == x2) first++;
        if (other->x2 == x2) other++;
    } while (first != last && other != other_last);
    return true;
}
static bool build_subtract(struct build *b, const struct rect *first, const struct rect *last,
        const struct rect *other, const struct rect *other_last, int32_t y1, int32_t y2) {
    int32_t x1 = first->x1;
    while (first != last && other != other_last) {
        if (other->x2 <= x1) { other++; continue; }
        if (other->x1 >= first->x2) {
            if (first->x2 > x1 && !build_push(b, x1, y1, first->x2, y2)) return false;
            if (++first != last) x1 = first->x1;
            continue;
        }
        if (other->x1 > x1 && !build_push(b, x1, y1, other->x1, y2)) return false;
        x1 = other->x2;
        if (x1 >= first->x2) { if (++first != last) x1 = first->x1; }
        else other++;
    }
    while (first != last) {
        if (first->x2 > x1 && !build_push(b, x1, y1, first->x2, y2)) return false;
        if (++first != last) x1 = first->x1;
    }
    return true;
}
static void build_coalesce(struct build *b, int *previous, int current) {
    int count = current - *previous;
    if (!count || count != b->count - current || b->rects[*previous].y2 != b->rects[current].y1) {
        *previous = current; return;
    }
    for (int i = 0; i < count; i++)
        if (b->rects[*previous + i].x1 != b->rects[current + i].x1 ||
                b->rects[*previous + i].x2 != b->rects[current + i].x2) {
            *previous = current; return;
        }
    int32_t y2 = b->rects[current].y2;
    for (int i = 0; i < count; i++) b->rects[*previous + i].y2 = y2;
    b->count = current;
}
static bool build_tail(struct build *b, int *previous, const struct rect *first,
        const struct rect *end, int32_t bottom) {
    const struct rect *band_end = first + 1;
    while (band_end != end && band_end->y1 == first->y1) band_end++;
    int current = b->count;
    if (!build_clipped(b, first, band_end, first->y1 > bottom ? first->y1 : bottom, first->y2))
        return false;
    build_coalesce(b, previous, current);
    return build_copy(b, band_end, end);
}
static const struct rect *find_band(const struct rect *first, const struct rect *last, int32_t y) {
    int low = 0, high = (int)(last - first);
    while (low < high) {
        int middle = (low + high) >> 1;
        if (first[middle].y2 <= y) low = middle + 1;
        else high = middle;
    }
    return first + low;
}

enum combine { COMBINE_UNION, COMBINE_INTERSECT, COMBINE_SUBTRACT };
static void region_store(struct region *region, const struct rect *rects, int count,
        const struct rect *known_extents) {
    if (count <= 0) { region_clear(region); return; }
    if (count == 1) { region->count = 1; region->extents = rects[0]; return; }
    if (count > region->capacity) {
        int capacity = 0;
        struct rect *grown = rects_take(count, &capacity);
        if (!grown) { region_clear(region); return; }
        region_release(region->rects, region->capacity);
        region->rects = grown;
        region->capacity = capacity;
    }
    region->count = count;
    memcpy(region->rects, rects, (size_t)count * sizeof(*rects));
    if (known_extents) { region->extents = *known_extents; return; }
    struct rect ext = { rects[0].x1, rects[0].y1, rects[0].x2, rects[count - 1].y2 };
    for (int i = 1; i < count; i++) {
        if (rects[i].x1 < ext.x1) ext.x1 = rects[i].x1;
        if (rects[i].x2 > ext.x2) ext.x2 = rects[i].x2;
    }
    region->extents = ext;
}
static inline void region_install(struct region *r, struct build *b, const struct rect *ext) {
    region_store(r, b->rects, b->count, ext);
    scratch = (struct build){ b->rects, 0, b->capacity };
}
static bool build_prefix(struct build *build, int *previous, const struct rect **cur,
        const struct rect *end, int32_t y, bool keep) {
    const struct rect *skip = find_band(*cur, end, y);
    if (keep) {
        if (!build_copy(build, *cur, skip)) return false;
        int32_t ly = build->rects[build->count - 1].y1;
        int prev = build->count - 1;
        while (prev > 0 && build->rects[prev - 1].y1 == ly) prev--;
        *previous = prev;
    }
    *cur = skip;
    return true;
}

static bool build_band_part(struct build *build, int *previous, const struct rect *first,
        const struct rect *band, int32_t bottom, int32_t limit) {
    int32_t start = first->y1 > bottom ? first->y1 : bottom;
    int32_t end = first->y2 < limit ? first->y2 : limit;
    if (start >= end) return true;
    int current = build->count;
    if (!build_clipped(build, first, band, start, end)) return false;
    build_coalesce(build, previous, current);
    return true;
}

static void region_set_pair(struct region *dst, struct rect first, struct rect second) {
    struct rect out[2] = { first, second }, ext = rect_union_box(first, second);
    region_store(dst, out, 2, &ext);
}

static void region_combine(struct region *dst, const struct region *a, const struct region *b,
        enum combine op) {
    if (!a->count) {
        if (op == COMBINE_UNION && b->count) region_copy(dst, b);
        else region_clear(dst);
        return;
    }
    if (!b->count) {
        if (op == COMBINE_INTERSECT) region_clear(dst);
        else region_copy(dst, a);
        return;
    }
    struct rect ae = a->extents, be = b->extents;
    if (rect_disjoint(&ae, &be)) {
        if (op == COMBINE_INTERSECT) { region_clear(dst); return; }
        if (op == COMBINE_SUBTRACT) { region_copy(dst, a); return; }
        if (dst == a && b->count == 1 && a->count > 1 && be.y1 > ae.y2 && a->count < a->capacity) {
            dst->rects[dst->count++] = be;
            dst->extents = rect_union_box(ae, be);
            return;
        }
        if (a->count == 1 && b->count == 1) {
            if ((ae.y1 == be.y1 && ae.y2 == be.y2 && (ae.x2 == be.x1 || be.x2 == ae.x1)) ||
                    (ae.x1 == be.x1 && ae.x2 == be.x2 && (ae.y2 == be.y1 || be.y2 == ae.y1))) {
                dst->count = 1;
                dst->extents = rect_union_box(ae, be);
                return;
            }
            if (ae.y1 == be.y1 && ae.y2 == be.y2) {
                region_set_pair(dst, ae.x1 < be.x1 ? ae : be, ae.x1 < be.x1 ? be : ae);
                return;
            }
            if (ae.y2 <= be.y1 || be.y2 <= ae.y1) {
                region_set_pair(dst, ae.y1 < be.y1 ? ae : be, ae.y1 < be.y1 ? be : ae);
                return;
            }
        }
    } else {
        if (b->count == 1 && rect_contains(&be, &ae)) {
            if (op == COMBINE_UNION) { dst->count = 1; dst->extents = be; }
            else if (op == COMBINE_INTERSECT) region_copy(dst, a);
            else region_clear(dst);
            return;
        }
        if (a->count == 1 && rect_contains(&ae, &be) && op != COMBINE_SUBTRACT) {
            region_copy(dst, op == COMBINE_UNION ? a : b);
            return;
        }
        if (a->count == 1 && b->count == 1) {
            if (op == COMBINE_INTERSECT) {
                dst->count = 1;
                dst->extents = (struct rect){
                    ae.x1 > be.x1 ? ae.x1 : be.x1, ae.y1 > be.y1 ? ae.y1 : be.y1,
                    ae.x2 < be.x2 ? ae.x2 : be.x2, ae.y2 < be.y2 ? ae.y2 : be.y2
                };
                return;
            }
            if (op == COMBINE_UNION) {
                if ((ae.y1 == be.y1 && ae.y2 == be.y2) || (ae.x1 == be.x1 && ae.x2 == be.x2)) {
                    dst->count = 1;
                    dst->extents = rect_union_box(ae, be);
                    return;
                }
            } else {
                struct rect out[4];
                int n = 0;
                int32_t my1 = ae.y1 > be.y1 ? ae.y1 : be.y1, my2 = ae.y2 < be.y2 ? ae.y2 : be.y2;
                if (ae.y1 < be.y1) out[n++] = (struct rect){ ae.x1, ae.y1, ae.x2, be.y1 };
                if (ae.x1 < be.x1) out[n++] = (struct rect){ ae.x1, my1, be.x1, my2 };
                if (be.x2 < ae.x2) out[n++] = (struct rect){ be.x2, my1, ae.x2, my2 };
                if (be.y2 < ae.y2) out[n++] = (struct rect){ ae.x1, be.y2, ae.x2, ae.y2 };
                region_store(dst, out, n, NULL);
                return;
            }
        }
    }
    const struct rect *first = region_rects(a), *first_end = first + a->count;
    const struct rect *other = region_rects(b), *other_end = other + b->count;
    if (op == COMBINE_UNION && b->count == 1 && rect_contains(&ae, &be)) {
        const struct rect *band = find_band(first, first_end, be.y1);
        if (band != first_end && band->y1 <= be.y1 && band->y2 >= be.y2)
            for (const struct rect *r = band; r != first_end && r->y1 == band->y1 && r->x1 <= be.x1; r++)
                if (r->x2 >= be.x2) { region_copy(dst, a); return; }
    }
    struct build build = scratch;
    bool append_first = op != COMBINE_INTERSECT, append_other = op == COMBINE_UNION;
    int previous = 0;
    if (first->y2 <= other->y1) {
        if (!build_prefix(&build, &previous, &first, first_end, other->y1, append_first)) goto out;
    } else if (other->y2 <= first->y1) {
        if (!build_prefix(&build, &previous, &other, other_end, first->y1, append_other)) goto out;
    }
    int32_t bottom = first == first_end ? (other == other_end ? 0 : other->y1) :
        other == other_end ? first->y1 : (first->y1 < other->y1 ? first->y1 : other->y1);
    while (first != first_end && other != other_end) {
        int32_t first_y1 = first->y1, other_y1 = other->y1;
        const struct rect *first_band = first + 1, *other_band = other + 1;
        while (first_band != first_end && first_band->y1 == first_y1) first_band++;
        while (other_band != other_end && other_band->y1 == other_y1) other_band++;
        int32_t top = first_y1;
        if (first_y1 < other_y1) {
            if (append_first && !build_band_part(&build, &previous, first, first_band, bottom, other_y1))
                goto out;
            top = other_y1;
        } else if (other_y1 < first_y1) {
            if (append_other && !build_band_part(&build, &previous, other, other_band, bottom, first_y1))
                goto out;
        }
        bottom = first->y2 < other->y2 ? first->y2 : other->y2;
        if (bottom > top) {
            int current = build.count;
            bool ok = op == COMBINE_UNION
                ? build_union(&build, first, first_band, other, other_band, top, bottom)
                : op == COMBINE_INTERSECT
                ? build_intersect(&build, first, first_band, other, other_band, top, bottom)
                : build_subtract(&build, first, first_band, other, other_band, top, bottom);
            if (!ok) goto out;
            build_coalesce(&build, &previous, current);
        }
        if (first->y2 == bottom) first = first_band;
        if (other->y2 == bottom) other = other_band;
    }
    if (first != first_end && append_first && !build_tail(&build, &previous, first, first_end, bottom))
        goto out;
    if (other != other_end && append_other && !build_tail(&build, &previous, other, other_end, bottom))
        goto out;
    struct rect uext = rect_union_box(ae, be);
    region_install(dst, &build, op == COMBINE_UNION ? &uext : NULL);
    return;
out:
    build.count = 0;
    region_install(dst, &build, NULL);
}

static int compare_rects(const void *left, const void *right) {
    const struct rect *a = left, *b = right;
    if (a->y1 != b->y1) return a->y1 < b->y1 ? -1 : 1;
    if (a->x1 != b->x1) return a->x1 < b->x1 ? -1 : 1;
    if (a->y2 != b->y2) return a->y2 < b->y2 ? -1 : 1;
    return a->x2 != b->x2 ? (a->x2 < b->x2 ? -1 : 1) : 0;
}
void region_init_rects(struct region *region, const struct rect *rects, int count) {
    region_init(region);
    if (count <= 0) return;
    if (count == 1) {
        if (rects[0].x1 < rects[0].x2 && rects[0].y1 < rects[0].y2) { region->extents = rects[0]; region->count = 1; }
        return;
    }
    struct rect *sorted = malloc((size_t)count * sizeof(*sorted));
    struct region *parts = calloc((size_t)count, sizeof(*parts));
    if (!sorted || !parts) { free(sorted); free(parts); return; }
    int kept = 0;
    for (int i = 0; i < count; i++)
        if (rects[i].x1 < rects[i].x2 && rects[i].y1 < rects[i].y2) sorted[kept++] = rects[i];
    if (kept > 1) qsort(sorted, (size_t)kept, sizeof(*sorted), compare_rects);
    for (int i = 0; i < kept; i++) { parts[i].extents = sorted[i]; parts[i].count = 1; }
    for (int num = kept; num > 1;) {
        int half = num / 2, first = num & 1;
        for (int j = first; j < half + first; j++) {
            region_union(&parts[j], &parts[j], &parts[j + half]);
            region_fini(&parts[j + half]);
        }
        num -= half;
    }
    if (kept) *region = parts[0];
    free(parts);
    free(sorted);
}
void region_copy(struct region *dst, const struct region *src) {
    if (dst != src) region_store(dst, region_rects(src), src->count, &src->extents);
}
bool region_contains_point(const struct region *region, int x, int y, struct rect *box) {
    if (!region->count || x < region->extents.x1 || x >= region->extents.x2 ||
            y < region->extents.y1 || y >= region->extents.y2) return false;
    if (region->count == 1) { if (box) *box = region->extents; return true; }
    const struct rect *rect = region->rects, *last = rect + region->count;
    for (rect = find_band(rect, last, y); rect != last; rect++) {
        if (y < rect->y1 || x < rect->x1) break;
        if (x >= rect->x2) continue;
        if (box) *box = *rect;
        return true;
    }
    return false;
}
enum region_overlap region_contains_rectangle_multi(const struct region *region, const struct rect *rect) {
    bool part_in = false, part_out = false;
    int32_t x = rect->x1, y = rect->y1;
    const struct rect *box = region->rects, *last = box + region->count;
    for (box = find_band(box, last, y); box != last; box++) {
        if (box->y2 <= y && (box = find_band(box, last, y)) == last) break;
        if (box->y1 > y) {
            part_out = true;
            if (part_in || box->y1 >= rect->y2) break;
            y = box->y1; x = rect->x1;
        }
        if (box->x2 <= x) continue;
        if (box->x1 > x) { part_out = true; if (part_in) break; }
        if (box->x1 < rect->x2) { part_in = true; if (part_out) break; }
        if (box->x2 >= rect->x2) {
            y = box->y2;
            if (y >= rect->y2) break;
            x = rect->x1;
        } else { part_out = true; break; }
    }
    return !part_in ? REGION_OUT : y < rect->y2 ? REGION_PART : REGION_IN;
}
void region_intersect(struct region *d, const struct region *a, const struct region *b) { region_combine(d, a, b, COMBINE_INTERSECT); }
void region_union(struct region *d, const struct region *a, const struct region *b) { region_combine(d, a, b, COMBINE_UNION); }
void region_subtract(struct region *d, const struct region *a, const struct region *b) { region_combine(d, a, b, COMBINE_SUBTRACT); }
void region_intersect_rect(struct region *d, const struct region *s, int x, int y, uint32_t w, uint32_t h) {
    struct region r; region_init_rect(&r, x, y, w, h);
    if (!s->count || !r.count || rect_disjoint(&s->extents, &r.extents)) { region_clear(d); return; }
    if (rect_contains(&r.extents, &s->extents)) { region_copy(d, s); return; }
    region_combine(d, s, &r, COMBINE_INTERSECT);
}
void region_union_rect(struct region *d, const struct region *s, int x, int y, uint32_t w, uint32_t h) {
    int32_t x2 = (int32_t)((uint32_t)x + w), y2 = (int32_t)((uint32_t)y + h);
    if (x >= x2 || y >= y2) { if (s->count) region_copy(d, s); else region_clear(d); return; }
    struct rect box = { x, y, x2, y2 };
    if (!s->count || rect_contains(&box, &s->extents)) { d->count = 1; d->extents = box; return; }
    if (s->count == 1 && rect_contains(&s->extents, &box)) { region_copy(d, s); return; }
    if (d == s && s->count > 1 && y > s->extents.y2 && s->count < s->capacity) {
        d->rects[d->count++] = box;
        d->extents = rect_union_box(s->extents, box);
        return;
    }
    struct region r = { box, NULL, 1, 0 };
    region_combine(d, s, &r, COMBINE_UNION);
}
void region_translate(struct region *region, int x, int y) {
    if (!x && !y) return;
    int64_t x1 = (int64_t)region->extents.x1 + x, y1 = (int64_t)region->extents.y1 + y;
    int64_t x2 = (int64_t)region->extents.x2 + x, y2 = (int64_t)region->extents.y2 + y;
    if (x2 <= REGION_MIN || y2 <= REGION_MIN || x1 >= REGION_MAX || y1 >= REGION_MAX) {
        region_clear(region); return;
    }
    if (region->count > 1)
        for (int i = 0; i < region->count; i++) {
            struct rect *r = &region->rects[i];
            r->x1 = (int32_t)(r->x1 + (int64_t)x); r->y1 = (int32_t)(r->y1 + (int64_t)y);
            r->x2 = (int32_t)(r->x2 + (int64_t)x); r->y2 = (int32_t)(r->y2 + (int64_t)y);
        }
    region->extents = (struct rect){ (int32_t)x1, (int32_t)y1, (int32_t)x2, (int32_t)y2 };
}
