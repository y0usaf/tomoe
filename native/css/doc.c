#include "internal.h"

void css_mark_dirty(struct css_doc *doc, int32_t idx, uint32_t flags) {
    if (!doc || idx < 0 || idx >= doc->node_capacity) return;
    struct css_node *n = &doc->nodes[idx];
    if (!n->in_use) return;
    n->dirty |= flags;
    uint32_t up = 0;
    if (flags & (CSS_DIRTY_STYLE | CSS_DIRTY_SUBTREE_STYLE)) up |= CSS_DIRTY_SUBTREE_STYLE;
    if (flags & (CSS_DIRTY_LAYOUT | CSS_DIRTY_SUBTREE_LAYOUT)) up |= CSS_DIRTY_SUBTREE_LAYOUT;
    if (!up) return;
    for (int32_t p = n->parent; p >= 0; p = doc->nodes[p].parent) {
        if ((doc->nodes[p].dirty & up) == up) break;
        doc->nodes[p].dirty |= up;
    }
}

void css_doc_set_font_metrics(struct css_doc *doc, css_font_metrics_fn font_metrics) {
    if (doc) doc->font_metrics = font_metrics;
}

static bool grow_nodes(struct css_doc *doc) {
    int32_t old = doc->node_capacity;
    int32_t capacity = old ? old * 2 : CSS_FIRST_NODES;
    if (capacity > CSS_MAX_NODES) capacity = CSS_MAX_NODES;
    if (capacity <= old) return false;
    struct css_node *nodes = realloc(doc->nodes, (size_t)capacity * sizeof(*nodes));
    if (!nodes) return false;
    memset(nodes + old, 0, (size_t)(capacity - old) * sizeof(*nodes));
    for (int32_t i = old; i < capacity; i++) {
        nodes[i].parent = -1;
        nodes[i].first_child = -1;
        nodes[i].last_child = -1;
        nodes[i].prev_sib = -1;
        nodes[i].next_sib = -1;
        nodes[i].cprop_head = -1;
        nodes[i].computed.grid_slot = -1;
        nodes[i].effective.grid_slot = -1;
    }
    doc->nodes = nodes;
    doc->node_capacity = capacity;
    return true;
}

struct css_doc *css_doc_create(css_measure_text_fn measure_text, void *measure_ctx) {
    struct css_doc *doc = calloc(1, sizeof(*doc));
    if (!doc) return NULL;
    doc->measure_text = measure_text;
    doc->measure_ctx = measure_ctx;
    doc->media = (struct css_media){ 1920.0, 1080.0, 1.0, true, false };
    doc->root = -1;
    doc->hovered_node = -1;
    doc->active_node = -1;
    doc->focused_node = -1;
    doc->next_node_id = 1;

    doc->cprops = calloc(CSS_MAX_CPROP_ENTRIES, sizeof(*doc->cprops));
    doc->expand_bufs = calloc(CSS_MAX_EXPAND_SLOTS, sizeof(*doc->expand_bufs));
    if (!grow_nodes(doc) || !doc->cprops || !doc->expand_bufs) {
        free(doc->nodes);
        free(doc->cprops);
        free(doc->expand_bufs);
        free(doc);
        return NULL;
    }
    for (int32_t i = 0; i < CSS_MAX_CPROP_ENTRIES - 1; i++) {
        doc->cprops[i].next = i + 1;
        doc->cprops[i].expand_slot = -1;
    }
    doc->cprops[CSS_MAX_CPROP_ENTRIES - 1].next = -1;
    doc->cprops[CSS_MAX_CPROP_ENTRIES - 1].expand_slot = -1;
    doc->cprop_free = 0;

    for (int16_t i = 0; i < CSS_MAX_EXPAND_SLOTS; i++)
        doc->expand_free[i] = i;
    doc->expand_free_count = CSS_MAX_EXPAND_SLOTS;

    css_arena_init(&doc->tree_arenas[0], CSS_MAX_ARENA_BYTES);
    css_arena_init(&doc->tree_arenas[1], CSS_MAX_ARENA_BYTES);
    css_arena_init(&doc->inline_scratch, 65536u);

    (void)css_arena_alloc(&doc->inline_scratch, 16);
    css_arena_reset(&doc->inline_scratch);
    return doc;
}

void css_doc_destroy(struct css_doc *doc) {
    if (!doc) return;
    for (size_t i = 0; i < doc->sheet_count; i++)
        css_sheet_destroy(doc->sheets[i]);
    css_arena_destroy(&doc->tree_arenas[0]);
    css_arena_destroy(&doc->tree_arenas[1]);
    css_arena_destroy(&doc->inline_scratch);
    free(doc->nodes);
    free(doc->cprops);
    free(doc->expand_bufs);
    free(doc);
}

void css_doc_set_media(struct css_doc *doc, const struct css_media *media) {
    if (!doc || !media) return;
    bool changed = (doc->media.width != media->width || doc->media.height != media->height ||
                    doc->media.scale != media->scale || doc->media.dark != media->dark ||
                    doc->media.reduced_motion != media->reduced_motion);
    doc->media = *media;
    if (changed && doc->root >= 0) {
        for (int32_t i = 0; i < doc->node_capacity; i++) {
            if (doc->nodes[i].in_use)
                doc->nodes[i].dirty |= CSS_DIRTY_STYLE | CSS_DIRTY_LAYOUT | CSS_DIRTY_PAINT;
        }
    }
}

bool css_doc_set_sheets(struct css_doc *doc, const struct css_sheet_desc *sheets, size_t count) {
    if (!doc) return false;
    for (size_t i = 0; i < doc->sheet_count; i++) {
        css_sheet_destroy(doc->sheets[i]);
        doc->sheets[i] = NULL;
    }
    doc->sheet_count = 0;
    doc->stats.rules_kept = 0;
    doc->stats.rules_dropped = 0;
    doc->stats.decls_kept = 0;
    doc->stats.decls_dropped = 0;
    doc->stats.unsupported_props = 0;
    doc->stats.keyframes_kept = 0;

    if (count > CSS_MAX_SHEETS) count = CSS_MAX_SHEETS;
    for (size_t i = 0; i < count; i++) {
        struct css_stats st;
        memset(&st, 0, sizeof(st));
        struct css_sheet *sh = css_sheet_parse(sheets[i].css, sheets[i].len,
            sheets[i].origin, sheets[i].layer, &st);
        if (!sh) return false;
        if (sheets[i].owner) sh->owner = css_arena_strdup(&sh->arena, sheets[i].owner);
        if (sheets[i].name) sh->name = css_arena_strdup(&sh->arena, sheets[i].name);
        doc->sheets[doc->sheet_count++] = sh;
        doc->stats.rules_kept += st.rules_kept;
        doc->stats.rules_dropped += st.rules_dropped;
        doc->stats.decls_kept += st.decls_kept;
        doc->stats.decls_dropped += st.decls_dropped;
        doc->stats.unsupported_props += st.unsupported_props;
        doc->stats.keyframes_kept += st.keyframes_kept;
    }
    css_doc_rebuild_layers(doc);
    if (doc->root >= 0) {
        for (int32_t i = 0; i < doc->node_capacity; i++) {
            if (doc->nodes[i].in_use)
                doc->nodes[i].dirty |= CSS_DIRTY_STYLE | CSS_DIRTY_LAYOUT | CSS_DIRTY_PAINT;
        }
    }
    return true;
}

static int32_t alloc_node(struct css_doc *doc) {
    int32_t i = 0;
    while (i < doc->node_capacity && doc->nodes[i].in_use) i++;
    if (i == doc->node_capacity && !grow_nodes(doc)) return -1;
    struct css_node *n = &doc->nodes[i];
    memset(n, 0, sizeof(*n));
    n->in_use = true;
    n->id_num = doc->next_node_id++;
    n->parent = -1;
    n->first_child = -1;
    n->last_child = -1;
    n->prev_sib = -1;
    n->next_sib = -1;
    n->cprop_head = -1;
    n->computed.grid_slot = -1;
    n->effective.grid_slot = -1;
    n->dirty = CSS_DIRTY_STYLE | CSS_DIRTY_LAYOUT | CSS_DIRTY_PAINT;
    doc->active_node_count++;
    return i;
}

static void free_subtree(struct css_doc *doc, int32_t idx) {
    if (idx < 0 || idx >= doc->node_capacity) return;
    struct css_node *n = &doc->nodes[idx];
    if (!n->in_use) return;
    for (int32_t c = n->first_child; c >= 0; ) {
        int32_t next = doc->nodes[c].next_sib;
        free_subtree(doc, c);
        c = next;
    }
    css_node_free_cprops(doc, idx);
    css_node_free_grid(doc, &n->computed);
    if (doc->hovered_node == idx) doc->hovered_node = -1;
    if (doc->active_node == idx) doc->active_node = -1;
    if (doc->focused_node == idx) doc->focused_node = -1;
    n->in_use = false;
    if (doc->active_node_count > 0) doc->active_node_count--;
}

static bool opt_str_eq(const char *a, const char *b) {
    if (!a || !a[0]) return !b || !b[0];
    if (!b || !b[0]) return false;
    return strcmp(a, b) == 0;
}

static void populate_node_props(struct css_doc *doc, struct css_arena *arena,
    int32_t idx, const struct css_input_node *in, bool is_new) {
    struct css_node *n = &doc->nodes[idx];
    bool style_changed = is_new;
    bool layout_changed = is_new;

    const char *in_tag = (in->tag && in->tag[0]) ? in->tag : "div";
    if (!opt_str_eq(n->tag, in_tag)) style_changed = true;
    if (!opt_str_eq(n->id, in->id)) style_changed = true;
    if (!opt_str_eq(n->class_raw, in->class_list)) style_changed = true;
    if (!opt_str_eq(n->inline_style, in->style)) style_changed = true;
    if (!opt_str_eq(n->text, in->text)) layout_changed = true;

    size_t ac = in->attr_count > CSS_MAX_ATTRS ? CSS_MAX_ATTRS : in->attr_count;
    if (ac != n->attr_count) style_changed = true;
    else {
        for (size_t i = 0; i < ac; i++) {
            if (!opt_str_eq(n->attrs[i].name, in->attrs[i].name) ||
                !opt_str_eq(n->attrs[i].val, in->attrs[i].value)) {
                style_changed = true;
                break;
            }
        }
    }

    n->tag = css_arena_strdup(arena, in_tag);
    n->key = (in->key && in->key[0]) ? css_arena_strdup(arena, in->key) : NULL;
    n->id = (in->id && in->id[0]) ? css_arena_strdup(arena, in->id) : NULL;
    n->class_raw = (in->class_list && in->class_list[0]) ? css_arena_strdup(arena, in->class_list) : NULL;
    n->inline_style = (in->style && in->style[0]) ? css_arena_strdup(arena, in->style) : NULL;
    n->text = (in->text && in->text[0]) ? css_arena_strdup(arena, in->text) : NULL;
    n->on_click = (in->on_click && in->on_click[0]) ? css_arena_strdup(arena, in->on_click) : NULL;
    n->on_hover = (in->on_hover && in->on_hover[0]) ? css_arena_strdup(arena, in->on_hover) : NULL;
    bool userdata_changed = (n->userdata != in->userdata);
    n->userdata = in->userdata;

    n->class_count = 0;
    if (n->class_raw) {
        const char *p = n->class_raw;
        while (*p && n->class_count < CSS_MAX_CLASSES) {
            while (*p == ' ' || *p == '\t' || *p == '\n') p++;
            const char *st = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\n') p++;
            if (p > st) n->classes[n->class_count++] = css_arena_strndup(arena, st, (size_t)(p - st));
        }
    }

    n->attr_count = (uint8_t)ac;
    for (size_t i = 0; i < ac; i++) {
        n->attrs[i].name = in->attrs[i].name ? css_arena_strdup(arena, in->attrs[i].name) : "";
        n->attrs[i].val = in->attrs[i].value ? css_arena_strdup(arena, in->attrs[i].value) : "";
    }

    if (style_changed) css_mark_dirty(doc, idx, CSS_DIRTY_STYLE | CSS_DIRTY_PAINT);
    if (layout_changed) css_mark_dirty(doc, idx, CSS_DIRTY_LAYOUT | CSS_DIRTY_PAINT);
    if (userdata_changed) css_mark_dirty(doc, idx, CSS_DIRTY_PAINT);
}

static void reconcile_children(struct css_doc *doc, struct css_arena *arena,
    int32_t parent_idx, const struct css_input_node *in_parent) {
    struct css_node *pn = &doc->nodes[parent_idx];

    int32_t old_kids[256];
    bool old_used[256];
    int old_n = 0;
    for (int32_t c = pn->first_child; c >= 0 && old_n < 256; c = doc->nodes[c].next_sib) {
        old_kids[old_n] = c;
        old_used[old_n] = false;
        old_n++;
    }

    int32_t new_first = -1, new_last = -1;
    int32_t new_count = 0;
    bool order_or_count_changed = ((size_t)old_n != in_parent->child_count);

    for (size_t i = 0; i < in_parent->child_count; i++) {
        const struct css_input_node *ci = &in_parent->children[i];
        const char *ctag = (ci->tag && ci->tag[0]) ? ci->tag : "div";
        int matched_pos = -1;

        if (ci->key && ci->key[0]) {
            for (int k = 0; k < old_n; k++) {
                if (!old_used[k] && doc->nodes[old_kids[k]].key &&
                    strcmp(doc->nodes[old_kids[k]].key, ci->key) == 0) {
                    matched_pos = k;
                    break;
                }
            }
        } else {

            int occ = 0;
            for (size_t prev = 0; prev < i; prev++) {
                const struct css_input_node *pi = &in_parent->children[prev];
                const char *ptag = (pi->tag && pi->tag[0]) ? pi->tag : "div";
                if ((!pi->key || !pi->key[0]) && css_strcaseeq(ptag, ctag)) occ++;
            }
            int seen = 0;
            for (int k = 0; k < old_n; k++) {
                if (!old_used[k] && !doc->nodes[old_kids[k]].key &&
                    doc->nodes[old_kids[k]].tag && css_strcaseeq(doc->nodes[old_kids[k]].tag, ctag)) {
                    if (seen == occ) { matched_pos = k; break; }
                    seen++;
                }
            }
        }

        int32_t node_idx = -1;
        bool is_new = false;
        if (matched_pos >= 0) {
            old_used[matched_pos] = true;
            node_idx = old_kids[matched_pos];
            if (matched_pos != (int)i) order_or_count_changed = true;
        } else {
            node_idx = alloc_node(doc);
            if (node_idx < 0) continue;
            is_new = true;
            order_or_count_changed = true;
        }

        struct css_node *cn = &doc->nodes[node_idx];
        cn->parent = parent_idx;
        cn->prev_sib = new_last;
        cn->next_sib = -1;
        bool sib_changed = (cn->sibling_index != (int32_t)new_count);
        cn->sibling_index = new_count;
        if (new_last >= 0) doc->nodes[new_last].next_sib = node_idx;
        else new_first = node_idx;
        new_last = node_idx;
        new_count++;

        populate_node_props(doc, arena, node_idx, ci, is_new);
        if (sib_changed) css_mark_dirty(doc, node_idx, CSS_DIRTY_STYLE);
        reconcile_children(doc, arena, node_idx, ci);
    }

    for (int k = 0; k < old_n; k++) {
        if (!old_used[k]) {
            free_subtree(doc, old_kids[k]);
            order_or_count_changed = true;
        }
    }

    pn = &doc->nodes[parent_idx];
    pn->first_child = new_first;
    pn->last_child = new_last;
    pn->child_count = new_count;
    if (order_or_count_changed) {
        css_mark_dirty(doc, parent_idx, CSS_DIRTY_LAYOUT | CSS_DIRTY_PAINT);

        for (int32_t c = new_first; c >= 0; c = doc->nodes[c].next_sib)
            css_mark_dirty(doc, c, CSS_DIRTY_STYLE);
    }
}

bool css_doc_reconcile(struct css_doc *doc, const struct css_input_node *root, double now) {
    if (!doc) return false;
    doc->last_now = now;
    int next_arena = 1 - doc->active_arena;
    struct css_arena *arena = &doc->tree_arenas[next_arena];
    css_arena_reset(arena);

    if (!root) {
        if (doc->root >= 0) {
            free_subtree(doc, doc->root);
            doc->root = -1;
        }
        doc->active_arena = next_arena;
        css_arena_reset(&doc->tree_arenas[1 - next_arena]);
        doc->stats.nodes_active = doc->active_node_count;
        return true;
    }

    const char *rtag = (root->tag && root->tag[0]) ? root->tag : "div";
    bool root_matches = (doc->root >= 0 && doc->nodes[doc->root].in_use &&
        ((root->key && root->key[0]) ?
            (doc->nodes[doc->root].key && strcmp(doc->nodes[doc->root].key, root->key) == 0) :
            (doc->nodes[doc->root].tag && css_strcaseeq(doc->nodes[doc->root].tag, rtag))));

    if (!root_matches) {
        if (doc->root >= 0) free_subtree(doc, doc->root);
        doc->root = alloc_node(doc);
        if (doc->root < 0) return false;
        populate_node_props(doc, arena, doc->root, root, true);
    } else {
        populate_node_props(doc, arena, doc->root, root, false);
    }
    reconcile_children(doc, arena, doc->root, root);

    doc->active_arena = next_arena;
    css_arena_reset(&doc->tree_arenas[1 - next_arena]);
    doc->stats.nodes_active = doc->active_node_count;

    css_doc_restyle(doc, now);
    return true;
}

static void mat_identity(double m[6]) {
    m[0] = 1; m[1] = 0; m[2] = 0; m[3] = 1; m[4] = 0; m[5] = 0;
}

static void mat_mul(const double a[6], const double b[6], double out[6]) {
    double r[6];
    r[0] = a[0] * b[0] + a[2] * b[1];
    r[1] = a[1] * b[0] + a[3] * b[1];
    r[2] = a[0] * b[2] + a[2] * b[3];
    r[3] = a[1] * b[2] + a[3] * b[3];
    r[4] = a[0] * b[4] + a[2] * b[5] + a[4];
    r[5] = a[1] * b[4] + a[3] * b[5] + a[5];
    memcpy(out, r, sizeof(r));
}

static bool mat_invert(const double m[6], double inv[6]) {
    double det = m[0] * m[3] - m[1] * m[2];
    if (fabs(det) < 1e-9) return false;
    double id = 1.0 / det;
    inv[0] = m[3] * id;
    inv[1] = -m[1] * id;
    inv[2] = -m[2] * id;
    inv[3] = m[0] * id;
    inv[4] = (m[2] * m[5] - m[3] * m[4]) * id;
    inv[5] = (m[1] * m[4] - m[0] * m[5]) * id;
    return true;
}

static void update_transforms_rec(struct css_doc *doc, int32_t idx,
    const double parent_mat[6], bool parent_has) {
    struct css_node *n = &doc->nodes[idx];
    if (!n->in_use) return;
    const struct css_transform *tr = &n->effective.transform;
    if (!tr->active) {
        memcpy(n->mat, parent_mat, sizeof(n->mat));
        n->has_mat = parent_has;
    } else {
        double ox = n->x + css_resolve_len(tr->origin_x, n->w);
        double oy = n->y + css_resolve_len(tr->origin_y, n->h);
        double tx = css_resolve_len(tr->tx, n->w);
        double ty = css_resolve_len(tr->ty, n->h);
        double rad = (double)tr->rotate_deg * (M_PI / 180.0);
        double c = cos(rad), s = sin(rad);
        double sx = (double)tr->sx, sy = (double)tr->sy;

        double loc[6];
        loc[0] = c * sx;
        loc[1] = s * sx;
        loc[2] = -s * sy;
        loc[3] = c * sy;
        loc[4] = (ox + tx) - (loc[0] * ox + loc[2] * oy);
        loc[5] = (oy + ty) - (loc[1] * ox + loc[3] * oy);
        mat_mul(parent_mat, loc, n->mat);
        n->has_mat = true;
    }
    for (int32_t ch = n->first_child; ch >= 0; ch = doc->nodes[ch].next_sib)
        update_transforms_rec(doc, ch, n->mat, n->has_mat);
}

static void update_all_transforms(struct css_doc *doc) {
    if (doc->root < 0) return;
    double id[6];
    mat_identity(id);
    update_transforms_rec(doc, doc->root, id, false);
}

void css_doc_layout_ex(struct css_doc *doc, double avail_width, double avail_height,
    bool definite_width, bool definite_height) {
    if (!doc || doc->root < 0) return;
    css_doc_restyle(doc, doc->last_now);
    css_layout_tree(doc, avail_width, avail_height, definite_width, definite_height);
    update_all_transforms(doc);
}

void css_doc_layout(struct css_doc *doc, double avail_width, double avail_height) {
    css_doc_layout_ex(doc, avail_width, avail_height, isfinite(avail_width), false);
}

static bool creates_stacking_context(const struct css_doc *doc, int32_t idx) {
    if (idx == doc->root) return true;
    const struct css_style *st = &doc->nodes[idx].effective;
    if (st->position != CSS_POS_STATIC && !st->z_index_auto) return true;
    if (st->opacity < 0.999f) return true;
    if (st->transform.active) return true;
    return false;
}

static void sort_sc_entries(struct css_sc_entry *arr, size_t n) {
    for (size_t i = 1; i < n; i++) {
        struct css_sc_entry k = arr[i];
        size_t j = i;
        while (j > 0 && (arr[j - 1].z_index > k.z_index ||
                (arr[j - 1].z_index == k.z_index && arr[j - 1].tree_order > k.tree_order))) {
            arr[j] = arr[j - 1];
            j--;
        }
        arr[j] = k;
    }
}

static void collect_child_sc(const struct css_doc *doc, int32_t idx,
    struct css_sc_entry *buf, size_t cap, size_t *count, int32_t *order_ctr) {
    const struct css_node *n = &doc->nodes[idx];
    for (int32_t c = n->first_child; c >= 0; c = doc->nodes[c].next_sib) {
        const struct css_node *cn = &doc->nodes[c];
        if (!cn->in_use || cn->effective.display == CSS_DISP_NONE) continue;
        int32_t ord = (*order_ctr)++;
        if (creates_stacking_context(doc, c)) {
            if (*count < cap) {
                buf[*count].node_idx = c;
                buf[*count].z_index = cn->effective.z_index_auto ? 0 : cn->effective.z_index;
                buf[*count].tree_order = ord;
                (*count)++;
            }
        } else {
            collect_child_sc(doc, c, buf, cap, count, order_ctr);
        }
    }
}

struct hit_clip { double x1, y1, x2, y2; };

static bool point_in_node(const struct css_node *n, double px, double py,
    double *lx_out, double *ly_out) {
    double lx = px, ly = py;
    if (n->has_mat) {
        double inv[6];
        if (!mat_invert(n->mat, inv)) return false;
        lx = inv[0] * px + inv[2] * py + inv[4];
        ly = inv[1] * px + inv[3] * py + inv[5];
    }
    if (lx >= n->x && ly >= n->y && lx < n->x + n->w && ly < n->y + n->h) {
        if (lx_out) *lx_out = lx - n->x;
        if (ly_out) *ly_out = ly - n->y;
        return true;
    }
    return false;
}

static bool clip_allows(const struct css_node *n, double px, double py) {
    const struct css_style *st = &n->effective;
    if (st->overflow_x == CSS_OVF_VISIBLE && st->overflow_y == CSS_OVF_VISIBLE) return true;
    double lx = px, ly = py;
    if (n->has_mat) {
        double inv[6];
        if (!mat_invert(n->mat, inv)) return false;
        lx = inv[0] * px + inv[2] * py + inv[4];
        ly = inv[1] * px + inv[3] * py + inv[5];
    }
    if (st->overflow_x != CSS_OVF_VISIBLE && (lx < n->x || lx >= n->x + n->w)) return false;
    if (st->overflow_y != CSS_OVF_VISIBLE && (ly < n->y || ly >= n->y + n->h)) return false;
    return true;
}

static int32_t hit_test_sc(struct css_doc *doc, int32_t sc_root, double px, double py,
    size_t sc_off, double *lx_out, double *ly_out);

static int32_t hit_test_non_sc_subtree(struct css_doc *doc, int32_t idx, double px, double py,
    size_t sc_off, double *lx_out, double *ly_out) {
    const struct css_node *n = &doc->nodes[idx];
    if (!n->in_use || n->effective.display == CSS_DISP_NONE) return -1;
    if (!clip_allows(n, px, py)) return -1;

    for (int32_t c = n->last_child; c >= 0; c = doc->nodes[c].prev_sib) {
        if (creates_stacking_context(doc, c)) continue;
        int32_t h = hit_test_non_sc_subtree(doc, c, px, py, sc_off, lx_out, ly_out);
        if (h >= 0) return h;
    }
    if (n->effective.visibility == 0 && n->effective.pointer_events == 0 &&
        point_in_node(n, px, py, lx_out, ly_out))
        return idx;
    return -1;
}

static int32_t hit_test_sc(struct css_doc *doc, int32_t sc_root, double px, double py,
    size_t sc_off, double *lx_out, double *ly_out) {
    const struct css_node *n = &doc->nodes[sc_root];
    if (!n->in_use || n->effective.display == CSS_DISP_NONE) return -1;
    if (!clip_allows(n, px, py)) return -1;

    size_t cap = sc_off < CSS_MAX_NODES ? (CSS_MAX_NODES - sc_off) : 0;
    size_t cnt = 0;
    int32_t ord = 0;
    struct css_sc_entry *buf = &doc->sc_scratch[sc_off];
    collect_child_sc(doc, sc_root, buf, cap, &cnt, &ord);
    sort_sc_entries(buf, cnt);
    size_t next_off = sc_off + cnt;

    for (size_t i = cnt; i > 0; i--) {
        if (buf[i - 1].z_index < 0) break;
        int32_t h = hit_test_sc(doc, buf[i - 1].node_idx, px, py, next_off, lx_out, ly_out);
        if (h >= 0) return h;
    }

    for (int32_t c = n->last_child; c >= 0; c = doc->nodes[c].prev_sib) {
        if (creates_stacking_context(doc, c)) continue;
        int32_t h = hit_test_non_sc_subtree(doc, c, px, py, next_off, lx_out, ly_out);
        if (h >= 0) return h;
    }

    for (size_t i = cnt; i > 0; i--) {
        if (buf[i - 1].z_index >= 0) continue;
        int32_t h = hit_test_sc(doc, buf[i - 1].node_idx, px, py, next_off, lx_out, ly_out);
        if (h >= 0) return h;
    }

    if (n->effective.visibility == 0 && n->effective.pointer_events == 0 &&
        point_in_node(n, px, py, lx_out, ly_out))
        return sc_root;
    return -1;
}

static bool is_ancestor_or_same(const struct css_doc *doc, int32_t anc, int32_t node) {
    int guard = 0;
    for (int32_t cur = node; cur >= 0 && guard++ < 128; cur = doc->nodes[cur].parent) {
        if (cur == anc) return true;
    }
    return false;
}

static bool apply_interactive_states(struct css_doc *doc, int32_t hover_n,
    int32_t active_n, int32_t focus_n, double now) {
    bool state_changed = false;
    for (int32_t i = 0; i < doc->node_capacity; i++) {
        struct css_node *n = &doc->nodes[i];
        if (!n->in_use) continue;
        uint32_t ns = 0;
        if (hover_n >= 0 && is_ancestor_or_same(doc, i, hover_n)) ns |= CSS_STATE_HOVER;
        if (active_n >= 0 && is_ancestor_or_same(doc, i, active_n)) ns |= CSS_STATE_ACTIVE;
        if (focus_n >= 0) {
            if (i == focus_n) ns |= CSS_STATE_FOCUS;
            if (is_ancestor_or_same(doc, i, focus_n)) ns |= CSS_STATE_FOCUS_WITHIN;
        }
        if (ns != n->state) {
            n->state = ns;
            css_mark_dirty(doc, i, CSS_DIRTY_STYLE);
            state_changed = true;
        }
    }
    doc->hovered_node = hover_n;
    doc->active_node = active_n;
    doc->focused_node = focus_n;

    doc->stats.relaid_last = 0;
    if (!state_changed) {
        doc->stats.restyled_last = 0;
        return false;
    }
    bool styled = css_doc_restyle(doc, now);
    if (doc->root >= 0 && doc->has_layout_size &&
        (doc->nodes[doc->root].dirty & (CSS_DIRTY_LAYOUT | CSS_DIRTY_SUBTREE_LAYOUT))) {
        css_layout_tree(doc, doc->avail_w, doc->avail_h, doc->definite_w, doc->definite_h);
    }
    update_all_transforms(doc);
    return styled;
}

bool css_doc_pointer(struct css_doc *doc, double x, double y, uint32_t buttons,
    double now, struct css_hit_result *hit_out) {
    if (hit_out) memset(hit_out, 0, sizeof(*hit_out));
    if (!doc || doc->root < 0) return false;

    uint32_t prev_buttons = doc->pointer_buttons;
    doc->pointer_inside = true;
    doc->pointer_x = x;
    doc->pointer_y = y;
    doc->pointer_buttons = buttons;
    doc->last_now = now;

    double lx = 0, ly = 0;
    int32_t hit = hit_test_sc(doc, doc->root, x, y, 0, &lx, &ly);
    int32_t new_active = (buttons != 0) ? hit : -1;
    int32_t new_focus = doc->focused_node;
    if (buttons != 0 && prev_buttons == 0) {

        int32_t f = -1;
        for (int32_t cur = hit; cur >= 0; cur = doc->nodes[cur].parent) {
            const struct css_node *cn = &doc->nodes[cur];
            if (cn->on_click || (cn->tag && (css_strcaseeq(cn->tag, "button") || css_strcaseeq(cn->tag, "item")))) {
                f = cur; break;
            }
        }
        new_focus = f;
    }

    bool repaint = apply_interactive_states(doc, hit, new_active, new_focus, now);

    if (hit_out && hit >= 0) {
        const struct css_node *hn = &doc->nodes[hit];
        hit_out->hit = true;
        hit_out->node_id = hn->id_num;
        hit_out->key = hn->key;
        hit_out->on_click = hn->on_click;
        hit_out->on_hover = hn->on_hover;
        hit_out->cursor = hn->effective.cursor ? hn->effective.cursor : "default";
        hit_out->local_x = lx;
        hit_out->local_y = ly;

        for (int32_t cur = hn->parent; cur >= 0 && (!hit_out->on_click || !hit_out->on_hover); cur = doc->nodes[cur].parent) {
            const struct css_node *an = &doc->nodes[cur];
            if (!hit_out->on_click && an->on_click) {
                hit_out->on_click = an->on_click;
                if (!hit_out->key && an->key) hit_out->key = an->key;
            }
            if (!hit_out->on_hover && an->on_hover) {
                hit_out->on_hover = an->on_hover;
                if (!hit_out->key && an->key) hit_out->key = an->key;
            }
        }
    }
    return repaint;
}

void css_doc_pointer_leave(struct css_doc *doc, double now, bool *repaint_out) {
    if (!doc) return;
    doc->pointer_inside = false;
    doc->pointer_buttons = 0;
    doc->last_now = now;
    bool rep = apply_interactive_states(doc, -1, -1, doc->focused_node, now);
    if (repaint_out) *repaint_out = rep;
}

bool css_doc_tick(struct css_doc *doc, double now, double *next_deadline_out) {
    if (!doc || doc->root < 0) {
        if (next_deadline_out) *next_deadline_out = -1.0;
        return false;
    }
    doc->last_now = now;
    doc->stats.relaid_last = 0;
    bool rep = css_doc_advance_anims(doc, now, next_deadline_out);
    if (rep) {
        if (doc->has_layout_size &&
            (doc->nodes[doc->root].dirty & (CSS_DIRTY_LAYOUT | CSS_DIRTY_SUBTREE_LAYOUT))) {
            css_layout_tree(doc, doc->avail_w, doc->avail_h, doc->definite_w, doc->definite_h);
        }
        update_all_transforms(doc);
    }
    return rep;
}

static uint32_t mul_alpha(uint32_t rgba, double alpha) {
    if (alpha >= 0.999) return rgba;
    if (alpha <= 0.0) return rgba & 0xffffff00u;
    uint32_t a = (uint32_t)((double)(rgba & 0xffu) * alpha + 0.5);
    if (a > 255u) a = 255u;
    return (rgba & 0xffffff00u) | a;
}

static void transform_box(const struct css_node *n,
    double x, double y, double w, double h,
    double *ox, double *oy, double *ow, double *oh, int *rot_out) {
    if (!n->has_mat) {
        *ox = x; *oy = y; *ow = w; *oh = h;
        if (rot_out) *rot_out = 0;
        return;
    }

    double cx[4] = { x, x + w, x + w, x };
    double cy[4] = { y, y, y + h, y + h };
    double minx = 1e18, miny = 1e18, maxx = -1e18, maxy = -1e18;
    for (int i = 0; i < 4; i++) {
        double tx = n->mat[0] * cx[i] + n->mat[2] * cy[i] + n->mat[4];
        double ty = n->mat[1] * cx[i] + n->mat[3] * cy[i] + n->mat[5];
        if (tx < minx) minx = tx;
        if (tx > maxx) maxx = tx;
        if (ty < miny) miny = ty;
        if (ty > maxy) maxy = ty;
    }
    *ox = minx; *oy = miny;
    *ow = fmax(0.0, maxx - minx);
    *oh = fmax(0.0, maxy - miny);
    if (rot_out) *rot_out = (int)lround(atan2(n->mat[1], n->mat[0]) * (180.0 / M_PI));
}

static void emit_node_hit(const struct css_node *n, double bx, double by, double bw,
    double bh, const struct css_painter *painter, void *pctx) {
    if ((n->on_click || n->on_hover) && n->effective.pointer_events == 0 &&
        bw > 0.0 && bh > 0.0 && painter->hit) {
        painter->hit(pctx, n->key ? n->key : (n->id ? n->id : ""),
            n->on_click, n->on_hover,
            (int)floor(bx), (int)floor(by), (int)ceil(bw), (int)ceil(bh));
    }
}

static void paint_node_self(struct css_doc *doc, int32_t idx, double alpha,
    const struct css_painter *painter, void *pctx) {
    const struct css_node *n = &doc->nodes[idx];
    const struct css_style *st = &n->effective;
    if (st->visibility != 0) return;

    double bx, by, bw, bh;
    int rot = 0;
    transform_box(n, n->x, n->y, n->w, n->h, &bx, &by, &bw, &bh, &rot);
    if (alpha <= 0.0) {
        emit_node_hit(n, bx, by, bw, bh, painter, pctx);
        return;
    }

    bool has_bg = (st->bg_fill != CSS_FILL_SOLID && st->bg_stop_count >= 2) ||
                  ((st->bg_color & 0xffu) != 0);
    bool has_shadow = (st->shadow_count > 0);
    if ((has_bg || has_shadow) && bw > 0.0 && bh > 0.0 && painter->shape) {
        struct css_paint_shape sh;
        memset(&sh, 0, sizeof(sh));
        sh.x = bx; sh.y = by; sh.width = bw; sh.height = bh;
        sh.radius = fmin((double)st->border_radius, fmin(bw, bh) * 0.5);
        sh.stroke = 0.0;
        sh.rgba = mul_alpha(st->bg_color, alpha);
        sh.fill = st->bg_fill;
        if (st->bg_fill != CSS_FILL_SOLID && st->bg_stop_count >= 2) {
            for (int i = 0; i < 4; i++) sh.geometry[i] = (double)st->bg_geom[i];
            sh.stop_count = st->bg_stop_count;
            for (int i = 0; i < st->bg_stop_count; i++) {
                sh.stop_at[i] = (double)st->bg_stop_at[i];
                sh.stop_rgba[i] = mul_alpha(st->bg_stop_rgba[i], alpha);
            }
        }
        sh.shadow_count = st->shadow_count;
        for (int i = 0; i < st->shadow_count; i++) {
            int src = st->shadow_count - 1 - i;
            sh.shadow[i][0] = (double)st->shadows[src].x;
            sh.shadow[i][1] = (double)st->shadows[src].y;
            sh.shadow[i][2] = (double)st->shadows[src].blur;
            sh.shadow[i][3] = (double)st->shadows[src].spread;
            sh.shadow_rgba[i] = mul_alpha(st->shadows[src].rgba, alpha);
            sh.shadow_inset[i] = st->shadows[src].inset;
        }
        painter->shape(pctx, &sh);
    }

    bool any_border = false;
    bool uniform_border = true;
    for (int i = 0; i < 4; i++) {
        if (st->border_style[i] != CSS_BSTYLE_NONE && st->border_width[i] > 0.0f &&
            (st->border_color[i] & 0xffu) != 0) any_border = true;
        if (i > 0 && (st->border_style[i] != st->border_style[0] ||
            fabsf(st->border_width[i] - st->border_width[0]) > 1e-4f ||
            st->border_color[i] != st->border_color[0]))
            uniform_border = false;
    }
    if (any_border && bw > 0.0 && bh > 0.0 && painter->shape) {
        if (uniform_border) {
            struct css_paint_shape sh;
            memset(&sh, 0, sizeof(sh));
            sh.x = bx; sh.y = by; sh.width = bw; sh.height = bh;
            sh.radius = fmin((double)st->border_radius, fmin(bw, bh) * 0.5);
            sh.stroke = (double)st->border_width[0];
            sh.rgba = mul_alpha(st->border_color[0], alpha);
            sh.fill = CSS_FILL_SOLID;
            painter->shape(pctx, &sh);
        } else {
            double side_rects[4][4] = {
                { bx, by, bw, st->border_width[0] },
                { bx + bw - st->border_width[1], by, st->border_width[1], bh },
                { bx, by + bh - st->border_width[2], bw, st->border_width[2] },
                { bx, by, st->border_width[3], bh }
            };
            for (int i = 0; i < 4; i++) {
                if (st->border_style[i] == CSS_BSTYLE_NONE || st->border_width[i] <= 0.0f) continue;
                uint32_t col = mul_alpha(st->border_color[i], alpha);
                if ((col & 0xffu) == 0) continue;
                struct css_paint_shape sh;
                memset(&sh, 0, sizeof(sh));
                sh.x = side_rects[i][0]; sh.y = side_rects[i][1];
                sh.width = side_rects[i][2]; sh.height = side_rects[i][3];
                sh.rgba = col;
                painter->shape(pctx, &sh);
            }
        }
    }

    if (st->outline_style != CSS_BSTYLE_NONE && st->outline_width > 0.0f &&
        (st->outline_color & 0xffu) != 0 && painter->shape) {
        double off = (double)st->outline_offset + (double)st->outline_width;
        struct css_paint_shape sh;
        memset(&sh, 0, sizeof(sh));
        sh.x = bx - off; sh.y = by - off;
        sh.width = bw + 2.0 * off; sh.height = bh + 2.0 * off;
        sh.radius = st->border_radius > 0 ? (double)st->border_radius + off : 0.0;
        sh.stroke = (double)st->outline_width;
        sh.rgba = mul_alpha(st->outline_color, alpha);
        painter->shape(pctx, &sh);
    }

    if (n->userdata && painter->custom && bw > 0.0 && bh > 0.0) {
        painter->custom(pctx, n->userdata, bx, by, bw, bh, alpha);
    }

    if (n->text && n->text[0] && painter->text) {
        css_transform_text(n->text, st->text_transform, doc->text_scratch, sizeof(doc->text_scratch));
        char *txt = doc->text_scratch;
        char font_desc[CSS_MAX_FONT_LEN + 32];
        css_format_font(st, font_desc, sizeof(font_desc));
        bool is_flex = (st->display == CSS_DISP_FLEX || st->display == CSS_DISP_INLINE_FLEX) && n->child_count == 0;
        bool is_row = is_flex && (st->flex_dir == CSS_FDIR_ROW || st->flex_dir == CSS_FDIR_ROW_REV);
        uint8_t h_align = st->text_align;
        if (is_flex) {
            uint8_t fl = is_row ? st->justify_content : st->align_items;
            if (fl == CSS_ALIGN_CENTER) h_align = CSS_TALIGN_CENTER;
            else if (fl == CSS_ALIGN_END) h_align = CSS_TALIGN_RIGHT;
        }
        uint8_t v_align = CSS_ALIGN_START;
        if (is_flex) v_align = is_row ? st->align_items : st->justify_content;

        if (st->white_space == CSS_WS_NOWRAP && st->text_overflow == 1 &&
            st->overflow_x != CSS_OVF_VISIBLE && n->cw > 0.0) {
            double tw = 0, th = 0;
            if (doc->measure_text)
                doc->measure_text(doc->measure_ctx, txt, font_desc, st->font_size, st->line_height, &tw, &th);
            else { tw = (double)strlen(txt) * (double)st->font_size * 0.6; th = (double)st->line_height; }
            if (tw > n->cw) {
                size_t tlen = strlen(txt);
                if (tlen > 3) {
                    size_t lo = 0, hi = tlen;
                    char tmp[CSS_MAX_TEXT_SCRATCH];
                    while (lo < hi) {
                        size_t mid = (lo + hi + 1) / 2;
                        if (mid + 4 > sizeof(tmp)) { hi = mid - 1; continue; }
                        memcpy(tmp, txt, mid);
                        memcpy(tmp + mid, "...", 4);
                        double mw = 0, mh = 0;
                        if (doc->measure_text)
                            doc->measure_text(doc->measure_ctx, tmp, font_desc, st->font_size, st->line_height, &mw, &mh);
                        else
                            mw = (double)(mid + 3) * (double)st->font_size * 0.6;
                        if (mw <= n->cw) lo = mid;
                        else hi = mid - 1;
                    }
                    if (lo + 4 <= sizeof(doc->text_scratch)) {
                        memcpy(txt + lo, "...", 4);
                    }
                }
            }
        }

struct css_text_line lines[64];
        double max_lw = 0.0, line_h = (double)st->line_height, total_h = 0.0;
        size_t nlines = css_wrap_text(doc, st, font_desc, txt,
            (st->white_space == CSS_WS_NORMAL && n->cw > 0.0) ? n->cw : INFINITY,
            lines, 64, &max_lw, &line_h, &total_h);
        struct css_font_metrics strut;
        css_text_metrics(doc, st, font_desc, NULL, &strut);
        double trim_top = 0.0, trim_bottom = 0.0;
        css_text_trim(st, &strut, line_h, &trim_top, &trim_bottom);
        double box_h = fmax(0.0, total_h - trim_top - trim_bottom);
        double base_y = n->cy;
        if (v_align == CSS_ALIGN_CENTER) base_y += (n->ch - box_h) * 0.5;
        else if (v_align == CSS_ALIGN_END) base_y += (n->ch - box_h);
        double snap = doc->media.scale > 0.0 ? doc->media.scale : 1.0;
        uint32_t col = mul_alpha(st->color, alpha);
        char lbuf[CSS_MAX_TEXT_SCRATCH];
        for (size_t li = 0; li < nlines; li++) {
            if (lines[li].len == 0) continue;
            size_t clen = lines[li].len;
            if (clen >= sizeof(lbuf)) clen = sizeof(lbuf) - 1;
            memcpy(lbuf, txt + lines[li].start, clen);
            lbuf[clen] = '\0';
            double tw = lines[li].width;
            struct css_font_metrics m;
            css_text_metrics(doc, st, font_desc, lbuf, &m);
            double mh = m.text_ascent + m.text_descent;
            double tx = n->cx;
            if (h_align == CSS_TALIGN_CENTER && tw < n->cw) tx += (n->cw - tw) * 0.5;
            else if (h_align == CSS_TALIGN_RIGHT && tw < n->cw) tx += (n->cw - tw);
            double line_top = base_y - trim_top + (double)li * line_h;
            double baseline = line_top + (line_h - (strut.ascent + strut.descent)) * 0.5 + strut.ascent;
            baseline = round(baseline * snap) / snap;
            double ty = baseline - m.text_ascent;
            double ptx, pty, ptw, pth;
            transform_box(n, tx, ty, tw, mh, &ptx, &pty, &ptw, &pth, &rot);            painter->text(pctx, ptx, pty, lbuf, font_desc,
                st->font_size, st->line_height, col, rot);
        }
    }

    emit_node_hit(n, bx, by, bw, bh, painter, pctx);
}

static void paint_sc(struct css_doc *doc, int32_t sc_root, double parent_alpha,
    size_t sc_off, const struct css_painter *painter, void *pctx);

static void paint_non_sc_subtree(struct css_doc *doc, int32_t idx, double alpha,
    size_t sc_off, const struct css_painter *painter, void *pctx) {
    const struct css_node *n = &doc->nodes[idx];
    if (!n->in_use || n->effective.display == CSS_DISP_NONE) return;
    paint_node_self(doc, idx, alpha, painter, pctx);

    bool clipped = (n->effective.overflow_x != CSS_OVF_VISIBLE ||
                    n->effective.overflow_y != CSS_OVF_VISIBLE);
    if (clipped && painter->clip_push) {
        double cx, cy, cw, ch;
        transform_box(n, n->x, n->y, n->w, n->h, &cx, &cy, &cw, &ch, NULL);
        painter->clip_push(pctx, (int)floor(cx), (int)floor(cy), (int)ceil(cw), (int)ceil(ch));
    }
    for (int32_t c = n->first_child; c >= 0; c = doc->nodes[c].next_sib) {
        if (creates_stacking_context(doc, c)) continue;
        paint_non_sc_subtree(doc, c, alpha, sc_off, painter, pctx);
    }
    if (clipped && painter->clip_pop) painter->clip_pop(pctx);
}

static void paint_sc(struct css_doc *doc, int32_t sc_root, double parent_alpha,
    size_t sc_off, const struct css_painter *painter, void *pctx) {
    const struct css_node *n = &doc->nodes[sc_root];
    if (!n->in_use || n->effective.display == CSS_DISP_NONE) return;
    double alpha = parent_alpha * (double)n->effective.opacity;
    if (!(alpha > 0.0)) alpha = 0.0;

    paint_node_self(doc, sc_root, alpha, painter, pctx);

    bool clipped = (n->effective.overflow_x != CSS_OVF_VISIBLE ||
                    n->effective.overflow_y != CSS_OVF_VISIBLE);
    if (clipped && painter->clip_push) {
        double cx, cy, cw, ch;
        transform_box(n, n->x, n->y, n->w, n->h, &cx, &cy, &cw, &ch, NULL);
        painter->clip_push(pctx, (int)floor(cx), (int)floor(cy), (int)ceil(cw), (int)ceil(ch));
    }

    size_t cap = sc_off < CSS_MAX_NODES ? (CSS_MAX_NODES - sc_off) : 0;
    size_t cnt = 0;
    int32_t ord = 0;
    struct css_sc_entry *buf = &doc->sc_scratch[sc_off];
    collect_child_sc(doc, sc_root, buf, cap, &cnt, &ord);
    sort_sc_entries(buf, cnt);
    size_t next_off = sc_off + cnt;

    size_t pos_start = 0;
    while (pos_start < cnt && buf[pos_start].z_index < 0) {
        paint_sc(doc, buf[pos_start].node_idx, alpha, next_off, painter, pctx);
        pos_start++;
    }

    for (int32_t c = n->first_child; c >= 0; c = doc->nodes[c].next_sib) {
        if (creates_stacking_context(doc, c)) continue;
        paint_non_sc_subtree(doc, c, alpha, next_off, painter, pctx);
    }

    for (size_t i = pos_start; i < cnt; i++) {
        paint_sc(doc, buf[i].node_idx, alpha, next_off, painter, pctx);
    }

    if (clipped && painter->clip_pop) painter->clip_pop(pctx);
}

void css_doc_paint(struct css_doc *doc, const struct css_painter *painter, void *painter_ctx) {
    if (!doc || !painter || doc->root < 0) return;
    paint_sc(doc, doc->root, 1.0, 0, painter, painter_ctx);
}

double css_doc_backdrop_blur(const struct css_doc *doc) {
    if (!doc || doc->root < 0) return 0.0;
    double best = 0.0;
    for (int32_t i = 0; i < doc->node_capacity; i++) {
        const struct css_node *n = &doc->nodes[i];
        if (!n->in_use || n->effective.display == CSS_DISP_NONE) continue;
        if ((double)n->effective.backdrop_blur > best)
            best = (double)n->effective.backdrop_blur;
    }
    return best;
}

double css_doc_backdrop_radius(const struct css_doc *doc) {
    if (!doc || doc->root < 0) return 0.0;
    const struct css_node *rn = &doc->nodes[doc->root];
    if (rn->in_use && rn->effective.backdrop_blur > 0.0f)
        return (double)rn->effective.border_radius;
    return 0.0;
}

static int32_t find_node_by_key_or_id(const struct css_doc *doc, const char *key_or_id) {
    if (!doc || !key_or_id) return -1;
    for (int32_t i = 0; i < doc->node_capacity; i++) {
        const struct css_node *n = &doc->nodes[i];
        if (!n->in_use) continue;
        if ((n->key && strcmp(n->key, key_or_id) == 0) ||
            (n->id && strcmp(n->id, key_or_id) == 0))
            return i;
    }
    return -1;
}

bool css_doc_node_box(const struct css_doc *doc, const char *key_or_id, struct css_box *out) {
    int32_t idx = find_node_by_key_or_id(doc, key_or_id);
    if (idx < 0 || !out) return false;
    const struct css_node *n = &doc->nodes[idx];
    *out = (struct css_box){ n->x, n->y, n->w, n->h, n->cx, n->cy, n->cw, n->ch };
    return true;
}

bool css_doc_root_box(const struct css_doc *doc, struct css_box *out) {
    if (!doc || doc->root < 0 || !out) return false;
    const struct css_node *n = &doc->nodes[doc->root];
    *out = (struct css_box){ n->x, n->y, n->w, n->h, n->cx, n->cy, n->cw, n->ch };
    return true;
}

bool css_doc_ink_box(const struct css_doc *doc, struct css_box *out) {
    if (!doc || doc->root < 0 || !out) return false;
    double x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
    for (int32_t i = 0; i < doc->node_capacity; i++) {
        const struct css_node *n = &doc->nodes[i];
        if (!n->in_use || !(n->w > 0.0) || !(n->h > 0.0)) continue;
        const struct css_style *st = &n->effective;
        if (st->display == CSS_DISP_NONE) continue;
        double bx0 = n->x, by0 = n->y, bx1 = n->x + n->w, by1 = n->y + n->h;
        double ix0 = bx0, iy0 = by0, ix1 = bx1, iy1 = by1;
        for (uint8_t k = 0; k < st->shadow_count && k < CSS_PAINT_SHADOWS; k++) {
            const struct css_shadow *sh = &st->shadows[k];
            if (sh->inset || !(sh->rgba & 0xffu)) continue;
            double grow = (double)sh->spread + (double)sh->blur;
            ix0 = fmin(ix0, bx0 + sh->x - grow);
            iy0 = fmin(iy0, by0 + sh->y - grow);
            ix1 = fmax(ix1, bx1 + sh->x + grow);
            iy1 = fmax(iy1, by1 + sh->y + grow);
        }
        if (st->outline_style != CSS_BSTYLE_NONE && st->outline_width > 0.0f) {
            double grow = (double)st->outline_offset + (double)st->outline_width;
            ix0 = fmin(ix0, bx0 - grow); iy0 = fmin(iy0, by0 - grow);
            ix1 = fmax(ix1, bx1 + grow); iy1 = fmax(iy1, by1 + grow);
        }
        x0 = fmin(x0, ix0); y0 = fmin(y0, iy0);
        x1 = fmax(x1, ix1); y1 = fmax(y1, iy1);
    }
    if (!(x1 > x0) || !(y1 > y0)) return false;
    *out = (struct css_box){ x0, y0, x1 - x0, y1 - y0, x0, y0, x1 - x0, y1 - y0 };
    return true;
}

bool css_doc_root_outer_box(const struct css_doc *doc, struct css_box *out) {
    if (!doc || doc->root < 0 || !out) return false;
    const struct css_node *n = &doc->nodes[doc->root];
    const struct css_style *st = &n->effective;
    double ref_w = isfinite(doc->avail_w) ? doc->avail_w : doc->media.width;
    double mr = css_resolve_len(st->margin[1], ref_w);
    double mb = css_resolve_len(st->margin[2], ref_w);
    *out = (struct css_box){
        0.0, 0.0, n->x + n->w + mr, n->y + n->h + mb,
        n->x, n->y, n->w, n->h
    };
    return true;
}

bool css_doc_node_style(const struct css_doc *doc, const char *key_or_id,
    uint32_t *color_out, uint32_t *bg_out, double *opacity_out, double *font_size_out) {
    int32_t idx = find_node_by_key_or_id(doc, key_or_id);
    if (idx < 0) return false;
    const struct css_style *st = &doc->nodes[idx].effective;
    if (color_out) *color_out = st->color;
    if (bg_out) *bg_out = st->bg_color;
    if (opacity_out) *opacity_out = (double)st->opacity;
    if (font_size_out) *font_size_out = (double)st->font_size;
    return true;
}

bool css_doc_node_state(const struct css_doc *doc, const char *key_or_id, uint32_t *state_out) {
    int32_t idx = find_node_by_key_or_id(doc, key_or_id);
    if (idx < 0 || !state_out) return false;
    *state_out = doc->nodes[idx].state;
    return true;
}

void css_doc_stats(const struct css_doc *doc, struct css_stats *out) {
    if (!doc || !out) return;
    *out = doc->stats;
    out->nodes_active = doc->active_node_count;
}
