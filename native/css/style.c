#include "internal.h"

static uint16_t find_or_add_layer(struct css_doc *doc, enum css_origin origin, const char *layer) {
    if (!layer || !*layer) return UINT16_MAX;
    int o = (int)origin;
    if (o < 0 || o >= 4) return UINT16_MAX;
    for (uint8_t i = 0; i < doc->layer_counts[o]; i++) {
        if (strcmp(doc->layer_names[o][i], layer) == 0) return i;
    }
    if (doc->layer_counts[o] < CSS_MAX_LAYERS) {
        uint8_t idx = doc->layer_counts[o]++;
        doc->layer_names[o][idx] = layer;
        return idx;
    }
    return UINT16_MAX - 1;
}

static uint16_t lookup_layer_rank(const struct css_doc *doc, enum css_origin origin, const char *layer) {
    if (!layer || !*layer) return UINT16_MAX;
    int o = (int)origin;
    if (o < 0 || o >= 4) return UINT16_MAX;
    for (uint8_t i = 0; i < doc->layer_counts[o]; i++) {
        if (strcmp(doc->layer_names[o][i], layer) == 0) return i;
    }
    return UINT16_MAX;
}

void css_doc_rebuild_layers(struct css_doc *doc) {
    memset(doc->layer_counts, 0, sizeof(doc->layer_counts));
    for (size_t i = 0; i < doc->sheet_count; i++) {
        const struct css_sheet *sh = doc->sheets[i];
        if (!sh) continue;
        for (uint8_t k = 0; k < sh->declared_layer_count; k++)
            find_or_add_layer(doc, sh->origin, sh->declared_layers[k]);
        for (uint32_t r = 0; r < sh->rule_count; r++) {
            if (sh->rules[r].layer)
                find_or_add_layer(doc, sh->origin, sh->rules[r].layer);
        }
    }
}

void css_node_free_cprops(struct css_doc *doc, int32_t idx) {
    struct css_node *n = &doc->nodes[idx];
    int32_t cur = n->cprop_head;
    while (cur >= 0) {
        int32_t next = doc->cprops[cur].next;
        if (doc->cprops[cur].expand_slot >= 0 &&
            doc->expand_free_count < CSS_MAX_EXPAND_SLOTS) {
            doc->expand_free[doc->expand_free_count++] = doc->cprops[cur].expand_slot;
        }
        doc->cprops[cur].expand_slot = -1;
        doc->cprops[cur].next = doc->cprop_free;
        doc->cprop_free = cur;
        cur = next;
    }
    n->cprop_head = -1;
}

void css_node_free_grid(struct css_doc *doc, struct css_style *st) {
    if (st->grid_slot >= 0 && st->grid_slot < CSS_MAX_GRID_DEFS) {
        doc->grids[st->grid_slot].in_use = false;
        st->grid_slot = -1;
    }
}

static void node_set_cprop(struct css_doc *doc, int32_t idx,
    const char *name, uint16_t name_len, const char *val, uint16_t val_len) {
    struct css_node *n = &doc->nodes[idx];

    const char *store_val = val;
    uint16_t store_len = val_len;
    int16_t slot = -1;
    if (memchr(val, '(', val_len) != NULL) {
        size_t elen = 0;
        const char *vis[CSS_MAX_VAR_DEPTH + 2];

        if (!css_expand_vars(doc, idx, val, val_len,
                doc->var_buf_b, sizeof(doc->var_buf_b), &elen, vis, 0))
            return;
        if (elen < CSS_EXPAND_SLOT_LEN && doc->expand_free_count > 0) {
            slot = doc->expand_free[--doc->expand_free_count];
            memcpy(doc->expand_bufs[slot], doc->var_buf_b, elen);
            doc->expand_bufs[slot][elen] = '\0';
            store_val = doc->expand_bufs[slot];
            store_len = (uint16_t)elen;
        }
    }

    for (int32_t cur = n->cprop_head; cur >= 0; cur = doc->cprops[cur].next) {
        if (doc->cprops[cur].name_len == name_len &&
            memcmp(doc->cprops[cur].name, name, name_len) == 0) {
            if (doc->cprops[cur].expand_slot >= 0 &&
                doc->expand_free_count < CSS_MAX_EXPAND_SLOTS) {
                doc->expand_free[doc->expand_free_count++] = doc->cprops[cur].expand_slot;
            }
            doc->cprops[cur].val = store_val;
            doc->cprops[cur].val_len = store_len;
            doc->cprops[cur].expand_slot = slot;
            return;
        }
    }
    if (doc->cprop_free < 0) {
        if (slot >= 0 && doc->expand_free_count < CSS_MAX_EXPAND_SLOTS)
            doc->expand_free[doc->expand_free_count++] = slot;
        return;
    }
    int32_t e = doc->cprop_free;
    doc->cprop_free = doc->cprops[e].next;
    doc->cprops[e].name = name;
    doc->cprops[e].name_len = name_len;
    doc->cprops[e].val = store_val;
    doc->cprops[e].val_len = store_len;
    doc->cprops[e].expand_slot = slot;
    doc->cprops[e].next = n->cprop_head;
    n->cprop_head = e;
}

const char *css_lookup_cprop(const struct css_doc *doc, int32_t node_idx,
    const char *name, size_t name_len, size_t *val_len_out) {
    int32_t cur_node = node_idx;
    int guard = 0;
    while (cur_node >= 0 && guard++ < 128) {
        const struct css_node *n = &doc->nodes[cur_node];
        for (int32_t e = n->cprop_head; e >= 0; e = doc->cprops[e].next) {
            if (doc->cprops[e].name_len == name_len &&
                memcmp(doc->cprops[e].name, name, name_len) == 0) {
                if (val_len_out) *val_len_out = doc->cprops[e].val_len;
                return doc->cprops[e].val;
            }
        }
        cur_node = n->parent;
    }
    return NULL;
}

static bool str_eq_opt_icase(const char *a, const char *b, bool icase) {
    if (!a || !b) return false;
    return icase ? css_strcaseeq(a, b) : (strcmp(a, b) == 0);
}

static bool match_attr(const struct css_node *n, const struct css_sel_attr *a) {
    const char *val = NULL;
    if (strcmp(a->name, "id") == 0) val = n->id;
    else if (strcmp(a->name, "class") == 0) val = n->class_raw;
    else {
        for (uint8_t i = 0; i < n->attr_count; i++) {
            if (strcmp(n->attrs[i].name, a->name) == 0) {
                val = n->attrs[i].val ? n->attrs[i].val : "";
                break;
            }
        }
    }
    if (!val) return false;
    if (a->op == CSS_ATTR_EXISTS) return true;
    if (!a->val) return false;
    size_t vlen = strlen(val), tlen = strlen(a->val);
    switch (a->op) {
    case CSS_ATTR_EQ:
        return str_eq_opt_icase(val, a->val, a->icase);
    case CSS_ATTR_WORD: {
        if (tlen == 0) return false;
        const char *p = val;
        while (*p) {
            while (*p == ' ' || *p == '\t') p++;
            const char *st = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            size_t wl = (size_t)(p - st);
            if (wl == tlen) {
                bool eq = true;
                for (size_t k = 0; k < wl; k++) {
                    char c1 = a->icase ? css_ascii_lower(st[k]) : st[k];
                    char c2 = a->icase ? css_ascii_lower(a->val[k]) : a->val[k];
                    if (c1 != c2) { eq = false; break; }
                }
                if (eq) return true;
            }
        }
        return false;
    }
    case CSS_ATTR_PREFIX:
        if (tlen == 0 || vlen < tlen) return false;
        for (size_t k = 0; k < tlen; k++) {
            char c1 = a->icase ? css_ascii_lower(val[k]) : val[k];
            char c2 = a->icase ? css_ascii_lower(a->val[k]) : a->val[k];
            if (c1 != c2) return false;
        }
        return true;
    case CSS_ATTR_SUFFIX:
        if (tlen == 0 || vlen < tlen) return false;
        for (size_t k = 0; k < tlen; k++) {
            char c1 = a->icase ? css_ascii_lower(val[vlen - tlen + k]) : val[vlen - tlen + k];
            char c2 = a->icase ? css_ascii_lower(a->val[k]) : a->val[k];
            if (c1 != c2) return false;
        }
        return true;
    case CSS_ATTR_SUBSTR:
        if (tlen == 0 || vlen < tlen) return false;
        for (size_t i = 0; i + tlen <= vlen; i++) {
            bool eq = true;
            for (size_t k = 0; k < tlen; k++) {
                char c1 = a->icase ? css_ascii_lower(val[i + k]) : val[i + k];
                char c2 = a->icase ? css_ascii_lower(a->val[k]) : a->val[k];
                if (c1 != c2) { eq = false; break; }
            }
            if (eq) return true;
        }
        return false;
    }
    return false;
}

static bool match_selector(const struct css_doc *doc, int32_t idx,
    const struct css_selector *sel);

static bool match_compound(const struct css_doc *doc, int32_t idx,
    const struct css_compound *c) {
    const struct css_node *n = &doc->nodes[idx];
    if (c->pseudos & CSS_P_NEVER_MATCH) return false;
    if (c->tag && !(c->tag[0] == '*' && c->tag[1] == '\0')) {
        if (!n->tag || !css_strcaseeq(n->tag, c->tag)) return false;
    }
    if (c->id) {
        if (!n->id || strcmp(n->id, c->id) != 0) return false;
    }
    for (uint8_t i = 0; i < c->class_count; i++) {
        bool found = false;
        for (uint8_t k = 0; k < n->class_count; k++) {
            if (strcmp(n->classes[k], c->classes[i]) == 0) { found = true; break; }
        }
        if (!found) return false;
    }
    for (uint8_t i = 0; i < c->attr_count; i++) {
        if (!match_attr(n, &c->attrs[i])) return false;
    }
    uint32_t pm = c->pseudos;
    if (pm) {
        if ((pm & CSS_P_ROOT) && idx != doc->root) return false;
        if ((pm & CSS_P_HOVER) && !(n->state & CSS_STATE_HOVER)) return false;
        if ((pm & CSS_P_ACTIVE) && !(n->state & CSS_STATE_ACTIVE)) return false;
        if ((pm & CSS_P_FOCUS) && !(n->state & CSS_STATE_FOCUS)) return false;
        if ((pm & CSS_P_FOCUS_WITHIN) && !(n->state & CSS_STATE_FOCUS_WITHIN)) return false;
        if ((pm & CSS_P_FIRST_CHILD) && n->prev_sib >= 0) return false;
        if ((pm & CSS_P_LAST_CHILD) && n->next_sib >= 0) return false;
        if ((pm & CSS_P_ONLY_CHILD) && (n->prev_sib >= 0 || n->next_sib >= 0)) return false;
        if ((pm & CSS_P_EMPTY) && (n->child_count > 0 || (n->text && n->text[0] != '\0')))
            return false;
        if (pm & CSS_P_NTH_CHILD) {
            int pos = n->sibling_index + 1;
            int a = c->nth_a, b = c->nth_b;
            if (a == 0) {
                if (pos != b) return false;
            } else {
                int diff = pos - b;
                if (diff % a != 0 || diff / a < 0) return false;
            }
        }
    }
    for (const struct css_func_pseudo *fp = c->func_pseudos; fp; fp = fp->next) {
        bool any = false;
        if (fp->args) {
            for (uint8_t i = 0; i < fp->args->count; i++) {
                if (match_selector(doc, idx, &fp->args->items[i])) { any = true; break; }
            }
        }
        if (fp->kind == CSS_FP_NOT) { if (any) return false; }
        else { if (!any) return false; }
    }
    return true;
}

static bool match_selector_at(const struct css_doc *doc, int32_t idx,
    const struct css_selector *sel, int part_i) {
    if (!match_compound(doc, idx, &sel->parts[part_i])) return false;
    if (part_i == 0) return true;
    uint8_t comb = sel->combs[part_i];
    const struct css_node *n = &doc->nodes[idx];
    switch (comb) {
    case CSS_COMB_CHILD:
        return n->parent >= 0 && match_selector_at(doc, n->parent, sel, part_i - 1);
    case CSS_COMB_DESCENDANT:
        for (int32_t p = n->parent; p >= 0; p = doc->nodes[p].parent) {
            if (match_selector_at(doc, p, sel, part_i - 1)) return true;
        }
        return false;
    case CSS_COMB_NEXT_SIB:
        return n->prev_sib >= 0 && match_selector_at(doc, n->prev_sib, sel, part_i - 1);
    case CSS_COMB_SUB_SIB:
        for (int32_t s = n->prev_sib; s >= 0; s = doc->nodes[s].prev_sib) {
            if (match_selector_at(doc, s, sel, part_i - 1)) return true;
        }
        return false;
    }
    return false;
}

static bool match_selector(const struct css_doc *doc, int32_t idx,
    const struct css_selector *sel) {
    if (!sel || sel->count == 0) return false;
    return match_selector_at(doc, idx, sel, (int)sel->count - 1);
}

static int cmp_spec(struct css_spec x, struct css_spec y) {
    if (x.a != y.a) return x.a < y.a ? -1 : 1;
    if (x.b != y.b) return x.b < y.b ? -1 : 1;
    if (x.c != y.c) return x.c < y.c ? -1 : 1;
    return 0;
}

static int cmp_matched_normal(const struct css_matched_rule *a, const struct css_matched_rule *b) {
    if (a->sheet->origin != b->sheet->origin)
        return a->sheet->origin < b->sheet->origin ? -1 : 1;
    if (a->layer_rank != b->layer_rank)
        return a->layer_rank < b->layer_rank ? -1 : 1;
    int sc = cmp_spec(a->rule->sel.spec, b->rule->sel.spec);
    if (sc != 0) return sc;
    return a->global_order < b->global_order ? -1 : (a->global_order > b->global_order ? 1 : 0);
}

static int cmp_matched_important(const struct css_matched_rule *a, const struct css_matched_rule *b) {

    if (a->sheet->origin != b->sheet->origin)
        return a->sheet->origin > b->sheet->origin ? -1 : 1;
    if (a->layer_rank != b->layer_rank)
        return a->layer_rank > b->layer_rank ? -1 : 1;
    int sc = cmp_spec(a->rule->sel.spec, b->rule->sel.spec);
    if (sc != 0) return sc;
    return a->global_order < b->global_order ? -1 : (a->global_order > b->global_order ? 1 : 0);
}

static void sort_matched(struct css_matched_rule *arr, size_t n, bool important) {
    for (size_t i = 1; i < n; i++) {
        struct css_matched_rule key = arr[i];
        size_t j = i;
        while (j > 0) {
            int c = important ? cmp_matched_important(&arr[j - 1], &key)
                              : cmp_matched_normal(&arr[j - 1], &key);
            if (c <= 0) break;
            arr[j] = arr[j - 1];
            j--;
        }
        arr[j] = key;
    }
}

static struct css_len lerp_len(struct css_len a, struct css_len b, double t) {
    if (a.kind != CSS_LEN_PX || b.kind != CSS_LEN_PX) return t < 0.5 ? a : b;
    return (struct css_len){
        (float)(a.px + (b.px - a.px) * t),
        (float)(a.pct + (b.pct - a.pct) * t),
        CSS_LEN_PX
    };
}

static struct css_transform lerp_transform(const struct css_transform *a,
    const struct css_transform *b, double t) {
    struct css_transform r = *b;
    r.active = a->active || b->active;
    r.tx = lerp_len(a->tx, b->tx, t);
    r.ty = lerp_len(a->ty, b->ty, t);
    r.sx = (float)(a->sx + (b->sx - a->sx) * t);
    r.sy = (float)(a->sy + (b->sy - a->sy) * t);
    r.rotate_deg = (float)(a->rotate_deg + (b->rotate_deg - a->rotate_deg) * t);
    return r;
}

static void lerp_shadows(const struct css_shadow *a, uint8_t ac,
    const struct css_shadow *b, uint8_t bc, double t,
    struct css_shadow *out, uint8_t *out_c) {
    uint8_t n = ac > bc ? ac : bc;
    if (n > CSS_PAINT_SHADOWS) n = CSS_PAINT_SHADOWS;
    *out_c = n;
    for (uint8_t i = 0; i < n; i++) {
        struct css_shadow sa = i < ac ? a[i] : (struct css_shadow){ 0, 0, 0, 0, 0, i < bc ? b[i].inset : 0 };
        struct css_shadow sb = i < bc ? b[i] : (struct css_shadow){ 0, 0, 0, 0, 0, i < ac ? a[i].inset : 0 };
        out[i].x = (float)(sa.x + (sb.x - sa.x) * t);
        out[i].y = (float)(sa.y + (sb.y - sa.y) * t);
        out[i].blur = (float)(sa.blur + (sb.blur - sa.blur) * t);
        out[i].spread = (float)(sa.spread + (sb.spread - sa.spread) * t);
        out[i].rgba = css_lerp_color_premul(sa.rgba, sb.rgba, t);
        out[i].inset = t < 0.5 ? sa.inset : sb.inset;
    }
}

static bool anim_prop_affects_layout(uint8_t ap) {
    switch (ap) {
    case CSS_AP_WIDTH: case CSS_AP_HEIGHT:
    case CSS_AP_TOP: case CSS_AP_RIGHT: case CSS_AP_BOTTOM: case CSS_AP_LEFT:
    case CSS_AP_PADDING_TOP: case CSS_AP_PADDING_RIGHT:
    case CSS_AP_PADDING_BOTTOM: case CSS_AP_PADDING_LEFT:
    case CSS_AP_MARGIN_TOP: case CSS_AP_MARGIN_RIGHT:
    case CSS_AP_MARGIN_BOTTOM: case CSS_AP_MARGIN_LEFT:
    case CSS_AP_BORDER_WIDTH: case CSS_AP_FONT_SIZE: case CSS_AP_GAP:
        return true;
    default:
        return false;
    }
}

static const struct css_trans_spec *find_trans_spec(const struct css_style *st, uint8_t ap) {
    const struct css_trans_spec *all_sp = NULL;
    for (uint8_t i = 0; i < st->trans_count; i++) {
        if (st->trans[i].prop == ap) return &st->trans[i];
        if (st->trans[i].prop == CSS_AP_ALL) all_sp = &st->trans[i];
    }
    return all_sp;
}

static bool len_diff(struct css_len a, struct css_len b) {
    return a.kind != b.kind || fabsf(a.px - b.px) > 1e-4f || fabsf(a.pct - b.pct) > 1e-4f;
}

static bool transform_diff(const struct css_transform *a, const struct css_transform *b) {
    return a->active != b->active || len_diff(a->tx, b->tx) || len_diff(a->ty, b->ty) ||
           fabsf(a->sx - b->sx) > 1e-4f || fabsf(a->sy - b->sy) > 1e-4f ||
           fabsf(a->rotate_deg - b->rotate_deg) > 1e-4f;
}

static bool shadows_diff(const struct css_style *a, const struct css_style *b) {
    if (a->shadow_count != b->shadow_count) return true;
    for (uint8_t i = 0; i < a->shadow_count; i++) {
        if (a->shadows[i].rgba != b->shadows[i].rgba ||
            a->shadows[i].inset != b->shadows[i].inset ||
            fabsf(a->shadows[i].x - b->shadows[i].x) > 1e-4f ||
            fabsf(a->shadows[i].y - b->shadows[i].y) > 1e-4f ||
            fabsf(a->shadows[i].blur - b->shadows[i].blur) > 1e-4f ||
            fabsf(a->shadows[i].spread - b->shadows[i].spread) > 1e-4f)
            return true;
    }
    return false;
}

static void cancel_trans(struct css_node *n, uint8_t ap) {
    for (uint8_t i = 0; i < n->active_trans_count; i++) {
        if (n->active_trans[i].prop == ap) {
            if (i + 1 < n->active_trans_count)
                memmove(&n->active_trans[i], &n->active_trans[i + 1],
                    (n->active_trans_count - i - 1) * sizeof(n->active_trans[0]));
            n->active_trans_count--;
            return;
        }
    }
}

static void start_or_retarget_trans(struct css_node *n, uint8_t ap,
    const struct css_trans_spec *sp, double now,
    const struct css_style *from_st, const struct css_style *to_st) {
    if (!sp || sp->duration <= 0.0f) { cancel_trans(n, ap); return; }

    struct css_active_trans *at = NULL;
    for (uint8_t i = 0; i < n->active_trans_count; i++) {
        if (n->active_trans[i].prop == ap) { at = &n->active_trans[i]; break; }
    }
    if (!at) {
        if (n->active_trans_count >= CSS_MAX_TRANSITIONS) return;
        at = &n->active_trans[n->active_trans_count++];
    }
    memset(at, 0, sizeof(*at));
    at->prop = ap;
    at->start_time = now;
    at->duration = sp->duration;
    at->delay = sp->delay;
    at->timing = sp->timing;
    switch (ap) {
    case CSS_AP_OPACITY: at->from.f = from_st->opacity; at->to.f = to_st->opacity; break;
    case CSS_AP_COLOR: at->from.c = from_st->color; at->to.c = to_st->color; break;
    case CSS_AP_BG_COLOR: at->from.c = from_st->bg_color; at->to.c = to_st->bg_color; break;
    case CSS_AP_BORDER_COLOR: at->from.c = from_st->border_color[0]; at->to.c = to_st->border_color[0]; break;
    case CSS_AP_OUTLINE_COLOR: at->from.c = from_st->outline_color; at->to.c = to_st->outline_color; break;
    case CSS_AP_WIDTH: at->from.len = from_st->width; at->to.len = to_st->width; break;
    case CSS_AP_HEIGHT: at->from.len = from_st->height; at->to.len = to_st->height; break;
    case CSS_AP_TOP: at->from.len = from_st->inset[0]; at->to.len = to_st->inset[0]; break;
    case CSS_AP_RIGHT: at->from.len = from_st->inset[1]; at->to.len = to_st->inset[1]; break;
    case CSS_AP_BOTTOM: at->from.len = from_st->inset[2]; at->to.len = to_st->inset[2]; break;
    case CSS_AP_LEFT: at->from.len = from_st->inset[3]; at->to.len = to_st->inset[3]; break;
    case CSS_AP_PADDING_TOP: at->from.len = from_st->padding[0]; at->to.len = to_st->padding[0]; break;
    case CSS_AP_PADDING_RIGHT: at->from.len = from_st->padding[1]; at->to.len = to_st->padding[1]; break;
    case CSS_AP_PADDING_BOTTOM: at->from.len = from_st->padding[2]; at->to.len = to_st->padding[2]; break;
    case CSS_AP_PADDING_LEFT: at->from.len = from_st->padding[3]; at->to.len = to_st->padding[3]; break;
    case CSS_AP_MARGIN_TOP: at->from.len = from_st->margin[0]; at->to.len = to_st->margin[0]; break;
    case CSS_AP_MARGIN_RIGHT: at->from.len = from_st->margin[1]; at->to.len = to_st->margin[1]; break;
    case CSS_AP_MARGIN_BOTTOM: at->from.len = from_st->margin[2]; at->to.len = to_st->margin[2]; break;
    case CSS_AP_MARGIN_LEFT: at->from.len = from_st->margin[3]; at->to.len = to_st->margin[3]; break;
    case CSS_AP_BORDER_WIDTH: at->from.f = from_st->border_width[0]; at->to.f = to_st->border_width[0]; break;
    case CSS_AP_BORDER_RADIUS: at->from.f = from_st->border_radius; at->to.f = to_st->border_radius; break;
    case CSS_AP_FONT_SIZE: at->from.f = from_st->font_size; at->to.f = to_st->font_size; break;
    case CSS_AP_GAP: at->from.len = from_st->row_gap; at->to.len = to_st->row_gap; break;
    case CSS_AP_TRANSFORM: at->from.tr = from_st->transform; at->to.tr = to_st->transform; break;
    case CSS_AP_BOX_SHADOW:
        at->from.sh.count = from_st->shadow_count;
        memcpy(at->from.sh.s, from_st->shadows, sizeof(from_st->shadows));
        at->to.sh.count = to_st->shadow_count;
        memcpy(at->to.sh.s, to_st->shadows, sizeof(to_st->shadows));
        break;
    default: break;
    }
}

static void check_start_transitions(struct css_doc *doc, struct css_node *n,
    const struct css_style *old_comp, const struct css_style *old_eff, double now) {
    if (doc->media.reduced_motion || n->computed.trans_count == 0) {
        n->active_trans_count = 0;
        return;
    }
    const struct css_style *nc = &n->computed;
    for (uint8_t i = 0; i < n->active_trans_count; ) {
        const struct css_trans_spec *es = find_trans_spec(nc, n->active_trans[i].prop);
        if (!es || es->duration <= 0.0f) {
            if (i + 1 < n->active_trans_count)
                memmove(&n->active_trans[i], &n->active_trans[i + 1],
                    (n->active_trans_count - i - 1) * sizeof(n->active_trans[0]));
            n->active_trans_count--;
        } else {
            i++;
        }
    }
    const struct css_trans_spec *sp;
    if (fabsf(old_comp->opacity - nc->opacity) > 1e-4f && (sp = find_trans_spec(nc, CSS_AP_OPACITY)))
        start_or_retarget_trans(n, CSS_AP_OPACITY, sp, now, old_eff, nc);
    if (old_comp->color != nc->color && (sp = find_trans_spec(nc, CSS_AP_COLOR)))
        start_or_retarget_trans(n, CSS_AP_COLOR, sp, now, old_eff, nc);
    if (old_comp->bg_color != nc->bg_color && (sp = find_trans_spec(nc, CSS_AP_BG_COLOR)))
        start_or_retarget_trans(n, CSS_AP_BG_COLOR, sp, now, old_eff, nc);
    if (old_comp->border_color[0] != nc->border_color[0] && (sp = find_trans_spec(nc, CSS_AP_BORDER_COLOR)))
        start_or_retarget_trans(n, CSS_AP_BORDER_COLOR, sp, now, old_eff, nc);
    if (old_comp->outline_color != nc->outline_color && (sp = find_trans_spec(nc, CSS_AP_OUTLINE_COLOR)))
        start_or_retarget_trans(n, CSS_AP_OUTLINE_COLOR, sp, now, old_eff, nc);
    if (len_diff(old_comp->width, nc->width) && (sp = find_trans_spec(nc, CSS_AP_WIDTH)))
        start_or_retarget_trans(n, CSS_AP_WIDTH, sp, now, old_eff, nc);
    if (len_diff(old_comp->height, nc->height) && (sp = find_trans_spec(nc, CSS_AP_HEIGHT)))
        start_or_retarget_trans(n, CSS_AP_HEIGHT, sp, now, old_eff, nc);
    for (int i = 0; i < 4; i++) {
        uint8_t ap_in = (uint8_t)(CSS_AP_TOP + i);
        if (len_diff(old_comp->inset[i], nc->inset[i]) && (sp = find_trans_spec(nc, ap_in)))
            start_or_retarget_trans(n, ap_in, sp, now, old_eff, nc);
        uint8_t ap_p = (uint8_t)(CSS_AP_PADDING_TOP + i);
        if (len_diff(old_comp->padding[i], nc->padding[i]) && (sp = find_trans_spec(nc, ap_p)))
            start_or_retarget_trans(n, ap_p, sp, now, old_eff, nc);
        uint8_t ap_m = (uint8_t)(CSS_AP_MARGIN_TOP + i);
        if (len_diff(old_comp->margin[i], nc->margin[i]) && (sp = find_trans_spec(nc, ap_m)))
            start_or_retarget_trans(n, ap_m, sp, now, old_eff, nc);
    }
    if (fabsf(old_comp->border_width[0] - nc->border_width[0]) > 1e-4f &&
        (sp = find_trans_spec(nc, CSS_AP_BORDER_WIDTH)))
        start_or_retarget_trans(n, CSS_AP_BORDER_WIDTH, sp, now, old_eff, nc);
    if (fabsf(old_comp->border_radius - nc->border_radius) > 1e-4f &&
        (sp = find_trans_spec(nc, CSS_AP_BORDER_RADIUS)))
        start_or_retarget_trans(n, CSS_AP_BORDER_RADIUS, sp, now, old_eff, nc);
    if (fabsf(old_comp->font_size - nc->font_size) > 1e-4f &&
        (sp = find_trans_spec(nc, CSS_AP_FONT_SIZE)))
        start_or_retarget_trans(n, CSS_AP_FONT_SIZE, sp, now, old_eff, nc);
    if (len_diff(old_comp->row_gap, nc->row_gap) && (sp = find_trans_spec(nc, CSS_AP_GAP)))
        start_or_retarget_trans(n, CSS_AP_GAP, sp, now, old_eff, nc);
    if (transform_diff(&old_comp->transform, &nc->transform) &&
        (sp = find_trans_spec(nc, CSS_AP_TRANSFORM)))
        start_or_retarget_trans(n, CSS_AP_TRANSFORM, sp, now, old_eff, nc);
    if (shadows_diff(old_comp, nc) && (sp = find_trans_spec(nc, CSS_AP_BOX_SHADOW)))
        start_or_retarget_trans(n, CSS_AP_BOX_SHADOW, sp, now, old_eff, nc);
}

static void sync_node_animations(struct css_node *n, double now) {
    struct css_active_anim next[CSS_MAX_ANIMATIONS];
    uint8_t cnt = 0;
    for (uint8_t i = 0; i < n->computed.anim_count && cnt < CSS_MAX_ANIMATIONS; i++) {
        const struct css_anim_spec *sp = &n->computed.anims[i];
        double st = now;
        for (uint8_t k = 0; k < n->active_anim_count; k++) {
            if (strcmp(n->active_anims[k].spec.name, sp->name) == 0) {
                st = n->active_anims[k].start_time;
                break;
            }
        }
        next[cnt].spec = *sp;
        next[cnt].start_time = st;
        next[cnt].active = true;
        cnt++;
    }
    n->active_anim_count = cnt;
    if (cnt) memcpy(n->active_anims, next, cnt * sizeof(*next));
}

static bool inherited_changed(const struct css_style *a, const struct css_style *b) {
    return a->color != b->color ||
           fabsf(a->font_size - b->font_size) > 1e-4f ||
           a->font_weight != b->font_weight ||
           a->font_style != b->font_style ||
           fabsf(a->line_height - b->line_height) > 1e-4f ||
           fabsf(a->letter_spacing - b->letter_spacing) > 1e-4f ||
           a->text_align != b->text_align ||
           a->white_space != b->white_space ||
           a->text_transform != b->text_transform ||
           a->text_box_over != b->text_box_over ||
           a->text_box_under != b->text_box_under ||
           a->visibility != b->visibility ||
           a->pointer_events != b->pointer_events ||
           strcmp(a->font_family, b->font_family) != 0;
}

static bool layout_style_changed(const struct css_style *a, const struct css_style *b) {
    if (a->display != b->display || a->position != b->position ||
        a->box_sizing != b->box_sizing || a->flex_dir != b->flex_dir ||
        a->flex_wrap != b->flex_wrap || a->justify_content != b->justify_content ||
        a->align_items != b->align_items || a->align_self != b->align_self ||
        a->align_content != b->align_content || a->order != b->order ||
        a->white_space != b->white_space || a->text_transform != b->text_transform ||
        a->text_box_trim != b->text_box_trim || a->text_box_over != b->text_box_over ||
        a->text_box_under != b->text_box_under ||
        fabsf(a->font_size - b->font_size) > 1e-4f ||
        fabsf(a->line_height - b->line_height) > 1e-4f ||
        fabsf(a->flex_grow - b->flex_grow) > 1e-4f ||
        fabsf(a->flex_shrink - b->flex_shrink) > 1e-4f ||
        fabsf(a->aspect_ratio - b->aspect_ratio) > 1e-4f ||
        len_diff(a->width, b->width) || len_diff(a->height, b->height) ||
        len_diff(a->min_width, b->min_width) || len_diff(a->max_width, b->max_width) ||
        len_diff(a->min_height, b->min_height) || len_diff(a->max_height, b->max_height) ||
        len_diff(a->flex_basis, b->flex_basis) ||
        len_diff(a->row_gap, b->row_gap) || len_diff(a->col_gap, b->col_gap) ||
        a->grid_slot != b->grid_slot ||
        a->grid_col_start != b->grid_col_start || a->grid_col_span != b->grid_col_span ||
        a->grid_row_start != b->grid_row_start || a->grid_row_span != b->grid_row_span)
        return true;
    for (int i = 0; i < 4; i++) {
        if (len_diff(a->margin[i], b->margin[i]) ||
            len_diff(a->padding[i], b->padding[i]) ||
            len_diff(a->inset[i], b->inset[i]) ||
            fabsf(a->border_width[i] - b->border_width[i]) > 1e-4f)
            return true;
    }
    return false;
}

static bool restyle_node_rec(struct css_doc *doc, int32_t idx, double now, bool force_children) {
    struct css_node *n = &doc->nodes[idx];
    if (!n->in_use) return false;
    bool self_dirty = force_children || !n->has_styled || (n->dirty & CSS_DIRTY_STYLE) != 0;
    if (!self_dirty && !(n->dirty & CSS_DIRTY_SUBTREE_STYLE)) return false;

    bool any_changed = false;
    bool propagate = force_children;

    if (self_dirty) {
        doc->stats.restyled_last++;
        struct css_style old_comp = n->computed;
        struct css_style old_eff = n->effective;
        bool had_styled = n->has_styled;

        css_node_free_cprops(doc, idx);
        css_node_free_grid(doc, &n->computed);

        const struct css_style *parent_st = (n->parent >= 0) ? &doc->nodes[n->parent].computed : NULL;
        css_style_init_defaults(&n->computed, parent_st);

        size_t mcount = 0;
        uint32_t gorder = 0;
        for (size_t si = 0; si < doc->sheet_count; si++) {
            const struct css_sheet *sh = doc->sheets[si];
            if (!sh) continue;
            for (uint32_t ri = 0; ri < sh->rule_count; ri++) {
                const struct css_rule *r = &sh->rules[ri];
                gorder++;
                if (r->media && !css_eval_media(r->media, &doc->media)) continue;
                if (!match_selector(doc, idx, &r->sel)) continue;
                if (mcount < CSS_MAX_MATCHED_RULES) {
                    doc->matched[mcount].sheet = sh;
                    doc->matched[mcount].rule = r;
                    doc->matched[mcount].layer_rank = lookup_layer_rank(doc, sh->origin, r->layer);
                    doc->matched[mcount].global_order = gorder;
                    mcount++;
                }
            }
        }

        css_arena_reset(&doc->inline_scratch);
        size_t inline_n = 0;
        if (n->inline_style && n->inline_style[0]) {
            inline_n = css_parse_inline_decls(n->inline_style, strlen(n->inline_style),
                doc->inline_decls, CSS_MAX_INLINE_DECLS, &doc->inline_scratch);
        }

        sort_matched(doc->matched, mcount, false);

        bool had_cprops = false;
        for (size_t i = 0; i < mcount; i++) {
            const struct css_rule *r = doc->matched[i].rule;
            for (uint16_t d = 0; d < r->decl_count; d++) {
                if (!r->decls[d].important && r->decls[d].prop == CSS_PROP_CUSTOM) {
                    node_set_cprop(doc, idx, r->decls[d].name, r->decls[d].name_len,
                        r->decls[d].val, r->decls[d].val_len);
                    had_cprops = true;
                }
            }
        }
        for (size_t d = 0; d < inline_n; d++) {
            if (!doc->inline_decls[d].important && doc->inline_decls[d].prop == CSS_PROP_CUSTOM) {
                node_set_cprop(doc, idx, doc->inline_decls[d].name, doc->inline_decls[d].name_len,
                    doc->inline_decls[d].val, doc->inline_decls[d].val_len);
                had_cprops = true;
            }
        }

        float root_fs = (doc->root >= 0 && doc->nodes[doc->root].has_styled) ?
            doc->nodes[doc->root].computed.font_size : 14.0f;
        struct css_val_ctx vctx = {
            .doc = doc,
            .node_idx = idx,
            .font_size = n->computed.font_size,
            .parent_font_size = parent_st ? parent_st->font_size : 14.0f,
            .root_font_size = (idx == doc->root) ? n->computed.font_size : root_fs,
            .current_color = n->computed.color
        };

        for (size_t i = 0; i < mcount; i++) {
            const struct css_rule *r = doc->matched[i].rule;
            for (uint16_t d = 0; d < r->decl_count; d++) {
                if (!r->decls[d].important &&
                    (r->decls[d].prop == CSS_PROP_FONT_SIZE || r->decls[d].prop == CSS_PROP_FONT ||
                     r->decls[d].prop == CSS_PROP_COLOR)) {
                    css_apply_decl(doc, idx, &n->computed, &r->decls[d], &vctx);
                    vctx.font_size = n->computed.font_size;
                    if (idx == doc->root) vctx.root_font_size = n->computed.font_size;
                    vctx.current_color = n->computed.color;
                }
            }
        }
        for (size_t d = 0; d < inline_n; d++) {
            if (!doc->inline_decls[d].important &&
                (doc->inline_decls[d].prop == CSS_PROP_FONT_SIZE ||
                 doc->inline_decls[d].prop == CSS_PROP_FONT ||
                 doc->inline_decls[d].prop == CSS_PROP_COLOR)) {
                css_apply_decl(doc, idx, &n->computed, &doc->inline_decls[d], &vctx);
                vctx.font_size = n->computed.font_size;
                if (idx == doc->root) vctx.root_font_size = n->computed.font_size;
                vctx.current_color = n->computed.color;
            }
        }

        for (size_t i = 0; i < mcount; i++) {
            const struct css_rule *r = doc->matched[i].rule;
            for (uint16_t d = 0; d < r->decl_count; d++) {
                if (!r->decls[d].important && r->decls[d].prop != CSS_PROP_CUSTOM)
                    css_apply_decl(doc, idx, &n->computed, &r->decls[d], &vctx);
            }
        }
        for (size_t d = 0; d < inline_n; d++) {
            if (!doc->inline_decls[d].important && doc->inline_decls[d].prop != CSS_PROP_CUSTOM)
                css_apply_decl(doc, idx, &n->computed, &doc->inline_decls[d], &vctx);
        }

        bool any_imp = false;
        for (size_t i = 0; i < mcount && !any_imp; i++)
            for (uint16_t d = 0; d < doc->matched[i].rule->decl_count; d++)
                if (doc->matched[i].rule->decls[d].important) { any_imp = true; break; }
        for (size_t d = 0; d < inline_n && !any_imp; d++)
            if (doc->inline_decls[d].important) any_imp = true;

        if (any_imp) {
            sort_matched(doc->matched, mcount, true);

            for (size_t i = 0; i < mcount; i++) {
                const struct css_rule *r = doc->matched[i].rule;
                for (uint16_t d = 0; d < r->decl_count; d++) {
                    if (r->decls[d].important && r->decls[d].prop == CSS_PROP_CUSTOM) {
                        node_set_cprop(doc, idx, r->decls[d].name, r->decls[d].name_len,
                            r->decls[d].val, r->decls[d].val_len);
                        had_cprops = true;
                    }
                }
            }
            for (size_t d = 0; d < inline_n; d++) {
                if (doc->inline_decls[d].important && doc->inline_decls[d].prop == CSS_PROP_CUSTOM) {
                    node_set_cprop(doc, idx, doc->inline_decls[d].name, doc->inline_decls[d].name_len,
                        doc->inline_decls[d].val, doc->inline_decls[d].val_len);
                    had_cprops = true;
                }
            }

            bool inline_imp_done = false;
            for (size_t i = 0; i < mcount; i++) {
                if (!inline_imp_done && doc->matched[i].sheet->origin < CSS_ORIGIN_AUTHOR) {
                    for (size_t d = 0; d < inline_n; d++) {
                        if (doc->inline_decls[d].important && doc->inline_decls[d].prop != CSS_PROP_CUSTOM)
                            css_apply_decl(doc, idx, &n->computed, &doc->inline_decls[d], &vctx);
                    }
                    inline_imp_done = true;
                }
                const struct css_rule *r = doc->matched[i].rule;
                for (uint16_t d = 0; d < r->decl_count; d++) {
                    if (r->decls[d].important && r->decls[d].prop != CSS_PROP_CUSTOM) {
                        css_apply_decl(doc, idx, &n->computed, &r->decls[d], &vctx);
                        vctx.font_size = n->computed.font_size;
                        vctx.current_color = n->computed.color;
                    }
                }
            }
            if (!inline_imp_done) {
                for (size_t d = 0; d < inline_n; d++) {
                    if (doc->inline_decls[d].important && doc->inline_decls[d].prop != CSS_PROP_CUSTOM)
                        css_apply_decl(doc, idx, &n->computed, &doc->inline_decls[d], &vctx);
                }
            }
        }

        if (n->computed.currentcolor_mask & 1u) n->computed.bg_color = n->computed.color;
        for (int i = 0; i < 4; i++)
            if (n->computed.currentcolor_mask & (1u << (1 + i)))
                n->computed.border_color[i] = n->computed.color;
        if (n->computed.currentcolor_mask & (1u << 5))
            n->computed.outline_color = n->computed.color;

        n->has_styled = true;
        if (had_styled) {
            check_start_transitions(doc, n, &old_comp, &old_eff, now);
            if (inherited_changed(&old_comp, &n->computed) || had_cprops)
                propagate = true;
            if (layout_style_changed(&old_comp, &n->computed))
                css_mark_dirty(doc, idx, CSS_DIRTY_LAYOUT | CSS_DIRTY_PAINT);
            else if (memcmp(&old_comp, &n->computed, sizeof(old_comp)) != 0)
                css_mark_dirty(doc, idx, CSS_DIRTY_PAINT);
        } else {
            css_mark_dirty(doc, idx, CSS_DIRTY_LAYOUT | CSS_DIRTY_PAINT);
            propagate = true;
        }
        sync_node_animations(n, now);
        n->effective = n->computed;
        any_changed = true;
    }

    n->dirty &= ~(CSS_DIRTY_STYLE | CSS_DIRTY_SUBTREE_STYLE);
    for (int32_t ch = n->first_child; ch >= 0; ch = doc->nodes[ch].next_sib) {
        if (restyle_node_rec(doc, ch, now, propagate)) any_changed = true;
    }
    return any_changed;
}

bool css_doc_restyle(struct css_doc *doc, double now) {
    doc->stats.restyled_last = 0;
    if (doc->root < 0) return false;
    bool ch = restyle_node_rec(doc, doc->root, now, false);
    if (ch) {
        double dummy = -1.0;
        css_doc_advance_anims(doc, now, &dummy);
    }
    return ch;
}

static const struct css_keyframes *find_keyframes(const struct css_doc *doc, const char *name) {
    const struct css_keyframes *best = NULL;
    for (size_t si = 0; si < doc->sheet_count; si++) {
        const struct css_sheet *sh = doc->sheets[si];
        if (!sh) continue;
        for (uint16_t i = 0; i < sh->kf_count; i++) {
            if (strcmp(sh->keyframes[i].name, name) == 0)
                best = &sh->keyframes[i];
        }
    }
    return best;
}

static void apply_kf_interpolated(struct css_doc *doc, int32_t idx,
    const struct css_keyframes *kf, double progress, struct css_style *eff) {
    if (!kf || kf->stop_count == 0) return;
    struct css_node *n = &doc->nodes[idx];
    float root_fs = (doc->root >= 0) ? doc->nodes[doc->root].computed.font_size : 14.0f;
    struct css_val_ctx vctx = {
        .doc = doc, .node_idx = idx,
        .font_size = n->computed.font_size,
        .parent_font_size = (n->parent >= 0) ? doc->nodes[n->parent].computed.font_size : 14.0f,
        .root_font_size = root_fs,
        .current_color = n->computed.color
    };

    int s0 = -1, s1 = -1;
    for (uint8_t i = 0; i < kf->stop_count; i++) {
        if (kf->stops[i].offset <= (float)progress + 1e-6f) s0 = i;
        if (kf->stops[i].offset >= (float)progress - 1e-6f && s1 < 0) s1 = i;
    }
    struct css_style st0 = n->computed, st1 = n->computed;
    double local_t = 0.0;
    if (s0 >= 0 && s1 >= 0 && s0 != s1) {
        for (uint16_t d = 0; d < kf->stops[s0].decl_count; d++)
            css_apply_decl(doc, idx, &st0, &kf->stops[s0].decls[d], &vctx);
        for (uint16_t d = 0; d < kf->stops[s1].decl_count; d++)
            css_apply_decl(doc, idx, &st1, &kf->stops[s1].decls[d], &vctx);
        double span = kf->stops[s1].offset - kf->stops[s0].offset;
        local_t = span > 1e-6 ? css_clamp01((progress - kf->stops[s0].offset) / span) : 1.0;
    } else if (s0 >= 0 && s1 < 0) {

        for (uint16_t d = 0; d < kf->stops[s0].decl_count; d++)
            css_apply_decl(doc, idx, &st0, &kf->stops[s0].decls[d], &vctx);
        double span = 1.0 - kf->stops[s0].offset;
        local_t = span > 1e-6 ? css_clamp01((progress - kf->stops[s0].offset) / span) : 1.0;
    } else if (s0 < 0 && s1 >= 0) {

        for (uint16_t d = 0; d < kf->stops[s1].decl_count; d++)
            css_apply_decl(doc, idx, &st1, &kf->stops[s1].decls[d], &vctx);
        double span = kf->stops[s1].offset;
        local_t = span > 1e-6 ? css_clamp01(progress / span) : 1.0;
    } else if (s0 >= 0) {
        for (uint16_t d = 0; d < kf->stops[s0].decl_count; d++)
            css_apply_decl(doc, idx, &st0, &kf->stops[s0].decls[d], &vctx);
        st1 = st0;
        local_t = 0.0;
    }

    if (fabsf(st0.opacity - st1.opacity) > 1e-4f || fabsf(st0.opacity - n->computed.opacity) > 1e-4f)
        eff->opacity = (float)(st0.opacity + (st1.opacity - st0.opacity) * local_t);
    if (st0.color != st1.color || st0.color != n->computed.color)
        eff->color = css_lerp_color_premul(st0.color, st1.color, local_t);
    if (st0.bg_color != st1.bg_color || st0.bg_color != n->computed.bg_color)
        eff->bg_color = css_lerp_color_premul(st0.bg_color, st1.bg_color, local_t);
    if (transform_diff(&st0.transform, &st1.transform) || transform_diff(&st0.transform, &n->computed.transform))
        eff->transform = lerp_transform(&st0.transform, &st1.transform, local_t);
    if (shadows_diff(&st0, &st1) || shadows_diff(&st0, &n->computed))
        lerp_shadows(st0.shadows, st0.shadow_count, st1.shadows, st1.shadow_count,
            local_t, eff->shadows, &eff->shadow_count);
    if (len_diff(st0.width, st1.width) || len_diff(st0.width, n->computed.width))
        eff->width = lerp_len(st0.width, st1.width, local_t);
    if (len_diff(st0.height, st1.height) || len_diff(st0.height, n->computed.height))
        eff->height = lerp_len(st0.height, st1.height, local_t);
    for (int i = 0; i < 4; i++) {
        if (len_diff(st0.inset[i], st1.inset[i]) || len_diff(st0.inset[i], n->computed.inset[i]))
            eff->inset[i] = lerp_len(st0.inset[i], st1.inset[i], local_t);
    }
    if (fabsf(st0.border_radius - st1.border_radius) > 1e-4f ||
        fabsf(st0.border_radius - n->computed.border_radius) > 1e-4f)
        eff->border_radius = (float)(st0.border_radius + (st1.border_radius - st0.border_radius) * local_t);
}

static void merge_deadline(double *best, double cand) {
    if (cand < 0.0) return;
    if (*best < 0.0 || cand < *best) *best = cand;
}

bool css_doc_advance_anims(struct css_doc *doc, double now, double *next_deadline_out) {
    bool repaint = false;
    double next_dl = -1.0;

    for (int32_t i = 0; i < doc->node_capacity; i++) {
        struct css_node *n = &doc->nodes[i];
        if (!n->in_use || !n->has_styled) continue;
        if (n->active_trans_count == 0 && n->active_anim_count == 0) continue;

        struct css_style prev_eff = n->effective;
        n->effective = n->computed;
        bool layout_dirty = false;

        uint8_t keep = 0;
        for (uint8_t ti = 0; ti < n->active_trans_count; ti++) {
            struct css_active_trans *at = &n->active_trans[ti];
            double elapsed = now - at->start_time - (double)at->delay;
            if (elapsed < 0.0) {

                merge_deadline(&next_dl, at->start_time + (double)at->delay);
                double e = 0.0;
                (void)e;

                if (at->prop == CSS_AP_OPACITY) n->effective.opacity = at->from.f;
                else if (at->prop == CSS_AP_COLOR) n->effective.color = at->from.c;
                else if (at->prop == CSS_AP_BG_COLOR) n->effective.bg_color = at->from.c;
                else if (at->prop == CSS_AP_TRANSFORM) n->effective.transform = at->from.tr;
                n->active_trans[keep++] = *at;
                continue;
            }
            double raw_t = at->duration > 1e-6f ? elapsed / (double)at->duration : 1.0;
            bool finished = (raw_t >= 1.0);
            double t = finished ? 1.0 : css_eval_timing(&at->timing, raw_t);
            switch (at->prop) {
            case CSS_AP_OPACITY:
                n->effective.opacity = (float)(at->from.f + (at->to.f - at->from.f) * t);
                break;
            case CSS_AP_COLOR:
                n->effective.color = css_lerp_color_premul(at->from.c, at->to.c, t);
                break;
            case CSS_AP_BG_COLOR:
                n->effective.bg_color = css_lerp_color_premul(at->from.c, at->to.c, t);
                break;
            case CSS_AP_BORDER_COLOR: {
                uint32_t c = css_lerp_color_premul(at->from.c, at->to.c, t);
                for (int k = 0; k < 4; k++) n->effective.border_color[k] = c;
                break;
            }
            case CSS_AP_OUTLINE_COLOR:
                n->effective.outline_color = css_lerp_color_premul(at->from.c, at->to.c, t);
                break;
            case CSS_AP_WIDTH: n->effective.width = lerp_len(at->from.len, at->to.len, t); break;
            case CSS_AP_HEIGHT: n->effective.height = lerp_len(at->from.len, at->to.len, t); break;
            case CSS_AP_TOP: case CSS_AP_RIGHT: case CSS_AP_BOTTOM: case CSS_AP_LEFT:
                n->effective.inset[at->prop - CSS_AP_TOP] = lerp_len(at->from.len, at->to.len, t);
                break;
            case CSS_AP_PADDING_TOP: case CSS_AP_PADDING_RIGHT:
            case CSS_AP_PADDING_BOTTOM: case CSS_AP_PADDING_LEFT:
                n->effective.padding[at->prop - CSS_AP_PADDING_TOP] = lerp_len(at->from.len, at->to.len, t);
                break;
            case CSS_AP_MARGIN_TOP: case CSS_AP_MARGIN_RIGHT:
            case CSS_AP_MARGIN_BOTTOM: case CSS_AP_MARGIN_LEFT:
                n->effective.margin[at->prop - CSS_AP_MARGIN_TOP] = lerp_len(at->from.len, at->to.len, t);
                break;
            case CSS_AP_BORDER_WIDTH: {
                float bw = (float)(at->from.f + (at->to.f - at->from.f) * t);
                for (int k = 0; k < 4; k++) n->effective.border_width[k] = bw;
                break;
            }
            case CSS_AP_BORDER_RADIUS:
                n->effective.border_radius = (float)(at->from.f + (at->to.f - at->from.f) * t);
                break;
            case CSS_AP_FONT_SIZE:
                n->effective.font_size = (float)(at->from.f + (at->to.f - at->from.f) * t);
                break;
            case CSS_AP_GAP:
                n->effective.row_gap = lerp_len(at->from.len, at->to.len, t);
                n->effective.col_gap = n->effective.row_gap;
                break;
            case CSS_AP_TRANSFORM:
                n->effective.transform = lerp_transform(&at->from.tr, &at->to.tr, t);
                break;
            case CSS_AP_BOX_SHADOW:
                lerp_shadows(at->from.sh.s, at->from.sh.count, at->to.sh.s, at->to.sh.count,
                    t, n->effective.shadows, &n->effective.shadow_count);
                break;
            default: break;
            }
            if (anim_prop_affects_layout(at->prop)) layout_dirty = true;
            if (!finished) {
                n->active_trans[keep++] = *at;
                merge_deadline(&next_dl, 0.0);
            }
            repaint = true;
        }
        n->active_trans_count = keep;

        for (uint8_t ai = 0; ai < n->active_anim_count; ai++) {
            struct css_active_anim *aa = &n->active_anims[ai];
            const struct css_anim_spec *sp = &aa->spec;
            if (doc->media.reduced_motion || sp->duration <= 1e-6f) continue;
            const struct css_keyframes *kf = find_keyframes(doc, sp->name);
            if (!kf) continue;
            if (sp->paused) continue;

            double elapsed = now - aa->start_time - (double)sp->delay;
            if (elapsed < 0.0) {
                merge_deadline(&next_dl, aa->start_time + (double)sp->delay);
                if (sp->fill_mode == CSS_AFILL_BACKWARDS || sp->fill_mode == CSS_AFILL_BOTH) {
                    double p = (sp->direction == CSS_ADIR_REVERSE || sp->direction == CSS_ADIR_ALT_REV) ? 1.0 : 0.0;
                    apply_kf_interpolated(doc, i, kf, p, &n->effective);
                }
                continue;
            }
            double total_iters = (sp->iterations < 0.0f) ? 1e18 : (double)sp->iterations;
            double iter_f = elapsed / (double)sp->duration;
            bool finished = (sp->iterations >= 0.0f && iter_f >= total_iters);
            double local_p = 0.0;
            int iter_idx = 0;
            if (finished) {
                if (sp->fill_mode != CSS_AFILL_FORWARDS && sp->fill_mode != CSS_AFILL_BOTH)
                    continue;
                iter_idx = (int)ceil(total_iters) - 1;
                if (iter_idx < 0) iter_idx = 0;
                local_p = 1.0;
            } else {
                iter_idx = (int)floor(iter_f);
                local_p = iter_f - (double)iter_idx;
                merge_deadline(&next_dl, 0.0);
                repaint = true;
            }
            bool rev = (sp->direction == CSS_ADIR_REVERSE) ||
                       (sp->direction == CSS_ADIR_ALT && (iter_idx & 1)) ||
                       (sp->direction == CSS_ADIR_ALT_REV && !(iter_idx & 1));
            if (rev) local_p = 1.0 - local_p;
            double eased = css_eval_timing(&sp->timing, local_p);
            apply_kf_interpolated(doc, i, kf, eased, &n->effective);
        }

        if (memcmp(&prev_eff, &n->effective, sizeof(prev_eff)) != 0) {
            repaint = true;
            if (layout_dirty || layout_style_changed(&prev_eff, &n->effective))
                css_mark_dirty(doc, i, CSS_DIRTY_LAYOUT | CSS_DIRTY_PAINT);
            else
                css_mark_dirty(doc, i, CSS_DIRTY_PAINT);
        }
    }

    if (next_deadline_out) *next_deadline_out = next_dl;
    return repaint;
}
