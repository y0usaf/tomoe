#include "internal.h"

void css_transform_text(const char *in, uint8_t text_transform, char *out, size_t cap) {
    if (!out || cap == 0) return;
    if (!in) { out[0] = '\0'; return; }
    size_t i = 0;
    bool word_start = true;
    while (in[i] && i + 1 < cap) {
        unsigned char c = (unsigned char)in[i];
        if (text_transform == CSS_TTRANS_UPPER) {
            out[i] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : (char)c;
        } else if (text_transform == CSS_TTRANS_LOWER) {
            out[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : (char)c;
        } else if (text_transform == CSS_TTRANS_CAP) {
            if (word_start && c >= 'a' && c <= 'z') out[i] = (char)(c - 'a' + 'A');
            else out[i] = (char)c;
            word_start = (c == ' ' || c == '\t' || c == '\n' || c == '-');
        } else {
            out[i] = (char)c;
        }
        i++;
    }
    out[i] = '\0';
}

static const char *css_weight_name(int16_t w) {
    if (w <= 0 || (w >= 380 && w <= 450)) return NULL;
    if (w < 250) return "Thin";
    if (w < 350) return "Light";
    if (w < 380) return "SemiLight";
    if (w <= 550) return "Medium";
    if (w <= 650) return "SemiBold";
    if (w <= 750) return "Bold";
    if (w <= 850) return "ExtraBold";
    return "Black";
}

void css_format_font(const struct css_style *st, char *out, size_t cap) {
    if (!out || cap == 0) return;
    const char *fam = st->font_family[0] ? st->font_family : "sans";
    const char *slant = st->font_style ? " italic" : "";
    const char *wname = css_weight_name(st->font_weight);
    if (wname)
        snprintf(out, cap, "%s%s %s", fam, slant, wname);
    else if (st->font_style)
        snprintf(out, cap, "%s%s", fam, slant);
    else
        snprintf(out, cap, "%s", fam);
}

static void measure_span(struct css_doc *doc, const struct css_style *st,
    const char *font_desc, const char *s, size_t len, double *w_out, double *h_out) {
    if (len == 0) { *w_out = 0.0; *h_out = (double)st->line_height; return; }
    char tmp[CSS_MAX_TEXT_SCRATCH];
    if (len >= sizeof(tmp)) len = sizeof(tmp) - 1;
    memcpy(tmp, s, len);
    tmp[len] = '\0';
    if (doc->measure_text) {
        doc->measure_text(doc->measure_ctx, tmp, font_desc,
            st->font_size, st->line_height, w_out, h_out);
    } else {
        *w_out = (double)len * (double)st->font_size * 0.6;
        *h_out = (double)st->line_height;
    }
}

void css_text_metrics(struct css_doc *doc, const struct css_style *st,
    const char *font_desc, const char *text, struct css_font_metrics *out) {
    double size = (double)st->font_size;
    *out = (struct css_font_metrics){ size * 0.8, size * 0.2, size * 0.7, size * 0.5,
        size * 0.8, size * 0.2 };
    if (doc->font_metrics)
        doc->font_metrics(doc->measure_ctx, text, font_desc, size, (double)st->line_height, out);
    if (!text) {
        out->text_ascent = out->ascent;
        out->text_descent = out->descent;
    }
}

void css_text_trim(const struct css_style *st, const struct css_font_metrics *m,
    double line_h, double *top_out, double *bottom_out) {
    double half = (line_h - (m->ascent + m->descent)) * 0.5;
    double top = 0.0, bottom = 0.0;
    if (st->text_box_trim & CSS_TBOX_TRIM_START) {
        top = half;
        if (st->text_box_over == CSS_TBOX_EDGE_CAP) top += m->ascent - m->cap_height;
        else if (st->text_box_over == CSS_TBOX_EDGE_EX) top += m->ascent - m->x_height;
    }
    if (st->text_box_trim & CSS_TBOX_TRIM_END) {
        bottom = half;
        if (st->text_box_under == CSS_TBOX_EDGE_ALPHABETIC) bottom += m->descent;
    }
    *top_out = top;
    *bottom_out = bottom;
}

size_t css_wrap_text(struct css_doc *doc, const struct css_style *st,
    const char *font_desc, const char *txt, double max_w,
    struct css_text_line *lines, size_t max_lines,
    double *max_line_w_out, double *line_h_out, double *total_h_out) {
    size_t count = 0;
    double max_lw = 0.0;
    double single_h = (double)st->line_height;
    if (!txt || !txt[0]) {
        if (max_line_w_out) *max_line_w_out = 0.0;
        if (line_h_out) *line_h_out = single_h;
        if (total_h_out) *total_h_out = 0.0;
        return 0;
    }
    bool do_wrap = (st->white_space == CSS_WS_NORMAL && max_w > 0.0 && isfinite(max_w));
    size_t total_len = strlen(txt);
    size_t pos = 0;
    while (pos < total_len && count < max_lines) {
        size_t para_end = pos;
        while (para_end < total_len && txt[para_end] != '\n') para_end++;
        size_t pstart = pos;
        size_t plen = para_end - pstart;
        double pw = 0.0, ph = 0.0;
        measure_span(doc, st, font_desc, txt + pstart, plen, &pw, &ph);
        if (!do_wrap || plen == 0 || pw <= max_w + 0.5) {
            if (lines) lines[count] = (struct css_text_line){ pstart, plen, pw };
            count++;
            if (pw > max_lw) max_lw = pw;
        } else {
            size_t cur = pstart;
            while (cur < para_end && count < max_lines) {
                while (cur < para_end && txt[cur] == ' ') cur++;
                if (cur >= para_end) break;
                size_t line_start = cur;
                size_t best_end = cur;
                double best_w = 0.0;
                size_t scan = cur;
                while (scan < para_end) {
                    size_t wend = scan;
                    while (wend < para_end && txt[wend] != ' ') wend++;
                    double cw = 0.0, ch = 0.0;
                    measure_span(doc, st, font_desc, txt + line_start, wend - line_start, &cw, &ch);
                    if (cw <= max_w + 0.5 || best_end == line_start) {
                        best_end = wend;
                        best_w = cw;
                        scan = wend;
                        while (scan < para_end && txt[scan] == ' ') scan++;
                    } else {
                        break;
                    }
                }
                if (lines) lines[count] = (struct css_text_line){ line_start, best_end - line_start, best_w };
                count++;
                if (best_w > max_lw) max_lw = best_w;
                cur = best_end;
                while (cur < para_end && txt[cur] == ' ') cur++;
            }
        }
        pos = (para_end < total_len) ? (para_end + 1) : total_len;
    }
    if (max_line_w_out) *max_line_w_out = max_lw;
    if (line_h_out) *line_h_out = single_h;
    if (total_h_out) *total_h_out = (double)count * single_h;
    return count;
}

static void measure_text_raw(struct css_doc *doc, const struct css_style *st,
    const char *text, double max_w, double *w_out, double *h_out) {
    if (!text || !text[0]) { *w_out = 0.0; *h_out = 0.0; return; }
    css_transform_text(text, st->text_transform, doc->text_scratch, sizeof(doc->text_scratch));
    char font_desc[CSS_MAX_FONT_LEN + 32];
    css_format_font(st, font_desc, sizeof(font_desc));
    double lw = 0.0, lh = 0.0, th = 0.0;
    size_t lines = css_wrap_text(doc, st, font_desc, doc->text_scratch, max_w, NULL, 64, &lw, &lh, &th);
    if (lines && st->text_box_trim) {
        struct css_font_metrics m;
        css_text_metrics(doc, st, font_desc, NULL, &m);
        double top = 0.0, bottom = 0.0;
        css_text_trim(st, &m, lh, &top, &bottom);
        th = fmax(0.0, th - top - bottom);
    }
    *w_out = lw;
    *h_out = th;
}

static double border_pad_x(const struct css_style *st, double cb_w) {
    double pl = css_resolve_len(st->padding[3], cb_w);
    double pr = css_resolve_len(st->padding[1], cb_w);
    double bl = (st->border_style[3] != CSS_BSTYLE_NONE) ? st->border_width[3] : 0.0;
    double br = (st->border_style[1] != CSS_BSTYLE_NONE) ? st->border_width[1] : 0.0;
    return pl + pr + bl + br;
}

static double border_pad_y(const struct css_style *st, double cb_w) {
    double pt = css_resolve_len(st->padding[0], cb_w);
    double pb = css_resolve_len(st->padding[2], cb_w);
    double bt = (st->border_style[0] != CSS_BSTYLE_NONE) ? st->border_width[0] : 0.0;
    double bb = (st->border_style[2] != CSS_BSTYLE_NONE) ? st->border_width[2] : 0.0;
    return pt + pb + bt + bb;
}

static double resolve_border_size(struct css_len l, double cb_ref, double bp, uint8_t box_sizing) {
    double v = css_resolve_len(l, cb_ref);
    if (box_sizing == CSS_BOX_CONTENT) v += bp;
    return v < bp ? bp : v;
}

static double clamp_size(double val, struct css_len min_l, struct css_len max_l,
    double cb_ref, double bp, uint8_t box_sizing) {
    if (max_l.kind == CSS_LEN_PX) {
        double mx = resolve_border_size(max_l, cb_ref, bp, box_sizing);
        if (val > mx) val = mx;
    }
    if (min_l.kind == CSS_LEN_PX) {
        double mn = resolve_border_size(min_l, cb_ref, bp, box_sizing);
        if (val < mn) val = mn;
    }
    if (val < bp) val = bp;
    return val;
}

static bool is_in_flow(const struct css_node *n) {
    return n->in_use && n->effective.display != CSS_DISP_NONE &&
           n->effective.position != CSS_POS_ABSOLUTE &&
           n->effective.position != CSS_POS_FIXED;
}

static void layout_node(struct css_doc *doc, int32_t idx,
    double x, double y, double avail_w, double avail_h,
    bool def_w, bool def_h, double fixed_w, double fixed_h,
    size_t scratch_off, int depth);

static void measure_intrinsic(struct css_doc *doc, int32_t idx,
    double avail_w, double avail_h, double *w_out, double *h_out,
    size_t scratch_off, int depth) {
    struct css_node *n = &doc->nodes[idx];
    const struct css_style *st = &n->effective;
    if (st->display == CSS_DISP_NONE || depth > 48) { *w_out = 0; *h_out = 0; return; }
    double cb_w = isfinite(avail_w) ? avail_w : doc->avail_w;
    double cb_h = isfinite(avail_h) ? avail_h : doc->avail_h;
    double bpx = border_pad_x(st, cb_w);
    double bpy = border_pad_y(st, cb_w);

    bool has_w = (st->width.kind == CSS_LEN_PX) && (st->width.pct == 0.0f || isfinite(avail_w));
    bool has_h = (st->height.kind == CSS_LEN_PX) && (st->height.pct == 0.0f || isfinite(avail_h));
    double w = has_w ? resolve_border_size(st->width, cb_w, bpx, st->box_sizing) : 0.0;
    double h = has_h ? resolve_border_size(st->height, cb_h, bpy, st->box_sizing) : 0.0;

    if (!has_w || !has_h) {
        double cw = 0.0, ch = 0.0;
        if (n->text && n->text[0]) {
            double max_tw = has_w ? fmax(0.0, w - bpx) :
                            (isfinite(avail_w) ? fmax(0.0, avail_w - bpx) : INFINITY);
            measure_text_raw(doc, st, n->text, max_tw, &cw, &ch);
        }
        bool is_flex = (st->display == CSS_DISP_FLEX || st->display == CSS_DISP_INLINE_FLEX);
        bool is_row = is_flex && (st->flex_dir == CSS_FDIR_ROW || st->flex_dir == CSS_FDIR_ROW_REV);
        double gap_x = css_resolve_len(st->col_gap, cb_w);
        double gap_y = css_resolve_len(st->row_gap, cb_h);
        int cnt = 0;
        double sum_w = 0, max_w = 0, sum_h = 0, max_h = 0;
        for (int32_t c = n->first_child; c >= 0; c = doc->nodes[c].next_sib) {
            struct css_node *cn = &doc->nodes[c];
            if (!is_in_flow(cn)) continue;
            double mw = 0, mh = 0;
            double inner_aw = has_w ? fmax(0.0, w - bpx) : (isfinite(avail_w) ? fmax(0.0, avail_w - bpx) : INFINITY);
            double inner_ah = has_h ? fmax(0.0, h - bpy) : (isfinite(avail_h) ? fmax(0.0, avail_h - bpy) : INFINITY);
            measure_intrinsic(doc, c, inner_aw, inner_ah, &mw, &mh, scratch_off, depth + 1);
            double ml = css_resolve_len(cn->effective.margin[3], cb_w);
            double mr = css_resolve_len(cn->effective.margin[1], cb_w);
            double mt = css_resolve_len(cn->effective.margin[0], cb_w);
            double mb = css_resolve_len(cn->effective.margin[2], cb_w);
            mw += ml + mr; mh += mt + mb;
            if (cnt > 0) { sum_w += gap_x; sum_h += gap_y; }
            sum_w += mw; sum_h += mh;
            if (mw > max_w) max_w = mw;
            if (mh > max_h) max_h = mh;
            cnt++;
        }
        if (cnt > 0) {
            if (is_row) {
                if (sum_w > cw) cw = sum_w;
                if (max_h > ch) ch = max_h;
            } else {
                if (max_w > cw) cw = max_w;
                if (sum_h > ch) ch = sum_h;
            }
        }
        if (!has_w) w = cw + bpx;
        if (!has_h) h = ch + bpy;
    }

    if (st->aspect_ratio > 0.0f) {
        if (has_w && !has_h) h = (w - bpx) / (double)st->aspect_ratio + bpy;
        else if (!has_w && has_h) w = (h - bpy) * (double)st->aspect_ratio + bpx;
    }

    *w_out = clamp_size(w, st->min_width, st->max_width, cb_w, bpx, st->box_sizing);
    *h_out = clamp_size(h, st->min_height, st->max_height, cb_h, bpy, st->box_sizing);
}

static void layout_flex(struct css_doc *doc, int32_t idx,
    double cx, double cy, double inner_w, double inner_h,
    bool has_w, bool has_h, double *used_w_out, double *used_h_out,
    size_t scratch_off, int depth) {
    struct css_node *n = &doc->nodes[idx];
    const struct css_style *st = &n->effective;
    bool is_row = (st->flex_dir == CSS_FDIR_ROW || st->flex_dir == CSS_FDIR_ROW_REV);
    bool is_rev = (st->flex_dir == CSS_FDIR_ROW_REV || st->flex_dir == CSS_FDIR_COL_REV);
    bool wrap = (st->flex_wrap == CSS_FWRAP_WRAP || st->flex_wrap == CSS_FWRAP_WRAP_REV);
    bool wrap_rev = (st->flex_wrap == CSS_FWRAP_WRAP_REV);

    double main_avail = is_row ? inner_w : inner_h;
    double cross_avail = is_row ? inner_h : inner_w;
    bool main_def = is_row ? has_w : has_h;
    bool cross_def = is_row ? has_h : has_w;
    double main_gap = is_row ? css_resolve_len(st->col_gap, inner_w) : css_resolve_len(st->row_gap, inner_h);
    double cross_gap = is_row ? css_resolve_len(st->row_gap, inner_h) : css_resolve_len(st->col_gap, inner_w);

    size_t count = 0;
    size_t max_items = (scratch_off < CSS_MAX_FLEX_SCRATCH) ? (CSS_MAX_FLEX_SCRATCH - scratch_off) : 0;
    struct css_flex_item *items = &doc->flex_scratch[scratch_off];
    int32_t dom_i = 0;
    for (int32_t c = n->first_child; c >= 0; c = doc->nodes[c].next_sib) {
        struct css_node *cn = &doc->nodes[c];
        if (!is_in_flow(cn)) continue;
        if (count >= max_items) break;
        struct css_flex_item *it = &items[count++];
        memset(it, 0, sizeof(*it));
        it->node_idx = c;
        it->dom_order = dom_i++;
        it->css_order = cn->effective.order;
    }
    if (count == 0) { *used_w_out = 0; *used_h_out = 0; return; }

    for (size_t i = 1; i < count; i++) {
        struct css_flex_item key = items[i];
        size_t j = i;
        while (j > 0 && items[j - 1].css_order > key.css_order) {
            items[j] = items[j - 1];
            j--;
        }
        items[j] = key;
    }

    size_t next_scratch = scratch_off + count;

    for (size_t i = 0; i < count; i++) {
        struct css_flex_item *it = &items[i];
        struct css_node *cn = &doc->nodes[it->node_idx];
        const struct css_style *cs = &cn->effective;
        double cbpx = border_pad_x(cs, inner_w);
        double cbpy = border_pad_y(cs, inner_w);
        double bp_main = is_row ? cbpx : cbpy;
        double bp_cross = is_row ? cbpy : cbpx;

        struct css_len m_ms = is_row ? cs->margin[3] : cs->margin[0];
        struct css_len m_me = is_row ? cs->margin[1] : cs->margin[2];
        struct css_len m_cs = is_row ? cs->margin[0] : cs->margin[3];
        struct css_len m_ce = is_row ? cs->margin[2] : cs->margin[1];
        it->auto_main_start = (m_ms.kind == CSS_LEN_AUTO);
        it->auto_main_end = (m_me.kind == CSS_LEN_AUTO);
        it->auto_cross_start = (m_cs.kind == CSS_LEN_AUTO);
        it->auto_cross_end = (m_ce.kind == CSS_LEN_AUTO);
        it->margin_main_start = css_resolve_len(m_ms, inner_w);
        it->margin_main_end = css_resolve_len(m_me, inner_w);
        it->margin_cross_start = css_resolve_len(m_cs, inner_w);
        it->margin_cross_end = css_resolve_len(m_ce, inner_w);

        struct css_len min_ml = is_row ? cs->min_width : cs->min_height;
        struct css_len max_ml = is_row ? cs->max_width : cs->max_height;
        struct css_len min_cl = is_row ? cs->min_height : cs->min_width;
        struct css_len max_cl = is_row ? cs->max_height : cs->max_width;
        it->min_main = (min_ml.kind == CSS_LEN_PX) ? resolve_border_size(min_ml, main_avail, bp_main, cs->box_sizing) : bp_main;
        it->max_main = (max_ml.kind == CSS_LEN_PX) ? resolve_border_size(max_ml, main_avail, bp_main, cs->box_sizing) : INFINITY;
        it->min_cross = (min_cl.kind == CSS_LEN_PX) ? resolve_border_size(min_cl, cross_avail, bp_cross, cs->box_sizing) : bp_cross;
        it->max_cross = (max_cl.kind == CSS_LEN_PX) ? resolve_border_size(max_cl, cross_avail, bp_cross, cs->box_sizing) : INFINITY;

        struct css_len main_prop = is_row ? cs->width : cs->height;
        double iw = 0, ih = 0;
        if (cs->flex_basis.kind == CSS_LEN_PX) {
            it->base_main = resolve_border_size(cs->flex_basis, main_def ? main_avail : 0.0, bp_main, cs->box_sizing);
        } else if (main_prop.kind == CSS_LEN_PX) {
            it->base_main = resolve_border_size(main_prop, main_def ? main_avail : 0.0, bp_main, cs->box_sizing);
        } else {
            measure_intrinsic(doc, it->node_idx, main_def ? inner_w : INFINITY, cross_def ? inner_h : INFINITY,
                &iw, &ih, next_scratch, depth + 1);
            it->base_main = is_row ? iw : ih;
        }
        double hyp = it->base_main;
        if (hyp > it->max_main) hyp = it->max_main;
        if (hyp < it->min_main) hyp = it->min_main;
        it->hyp_main = hyp;
        it->final_main = hyp;
    }

    int num_lines = 1;
    size_t line_start[64], line_end[64];
    line_start[0] = 0;
    double cur_main = 0.0;
    for (size_t i = 0; i < count; i++) {
        double outer = items[i].hyp_main + items[i].margin_main_start + items[i].margin_main_end;
        if (wrap && main_def && i > line_start[num_lines - 1] &&
            cur_main + main_gap + outer > main_avail + 0.01 && num_lines < 64) {
            line_end[num_lines - 1] = i;
            line_start[num_lines] = i;
            num_lines++;
            cur_main = outer;
        } else {
            if (i > line_start[num_lines - 1]) cur_main += main_gap;
            cur_main += outer;
        }
        items[i].line = num_lines - 1;
    }
    line_end[num_lines - 1] = count;

    double line_cross[64];
    double max_line_main = 0.0;
    double total_cross = 0.0;

    for (int li = 0; li < num_lines; li++) {
        size_t s = line_start[li], e = line_end[li];
        size_t ln = e - s;
        double gaps = ln > 1 ? main_gap * (double)(ln - 1) : 0.0;
        double hyp_sum = gaps;
        for (size_t i = s; i < e; i++)
            hyp_sum += items[i].hyp_main + items[i].margin_main_start + items[i].margin_main_end;

        if (main_def) {
            bool growing = (hyp_sum < main_avail);
            for (size_t i = s; i < e; i++) {
                const struct css_style *cs = &doc->nodes[items[i].node_idx].effective;
                double flex = growing ? (double)cs->flex_grow : (double)cs->flex_shrink;
                items[i].frozen = (flex <= 0.0) ||
                    (growing && items[i].base_main > items[i].hyp_main) ||
                    (!growing && items[i].base_main < items[i].hyp_main);
                items[i].final_main = items[i].frozen ? items[i].hyp_main : items[i].base_main;
            }
            for (int iter = 0; iter < 64; iter++) {
                bool any_unfrozen = false;
                double used = gaps;
                double total_flex = 0.0;
                double sum_scaled = 0.0;
                for (size_t i = s; i < e; i++) {
                    const struct css_style *cs = &doc->nodes[items[i].node_idx].effective;
                    used += items[i].margin_main_start + items[i].margin_main_end;
                    if (items[i].frozen) {
                        used += items[i].final_main;
                    } else {
                        any_unfrozen = true;
                        used += items[i].base_main;
                        if (growing) total_flex += (double)cs->flex_grow;
                        else {
                            total_flex += (double)cs->flex_shrink;
                            sum_scaled += (double)cs->flex_shrink * fmax(1.0, items[i].base_main);
                        }
                    }
                }
                if (!any_unfrozen) break;
                double rem = main_avail - used;
                if (growing && rem < 0.0) rem = 0.0;
                if (!growing && rem > 0.0) rem = 0.0;

                double min_viol = 0.0, max_viol = 0.0;
                for (size_t i = s; i < e; i++) {
                    if (items[i].frozen) continue;
                    const struct css_style *cs = &doc->nodes[items[i].node_idx].effective;
                    double target = items[i].base_main;
                    if (growing && total_flex > 0.0) {
                        target += rem * ((double)cs->flex_grow / total_flex);
                    } else if (!growing && sum_scaled > 0.0) {
                        double sc = (double)cs->flex_shrink * fmax(1.0, items[i].base_main);
                        target += rem * (sc / sum_scaled);
                    }
                    double clamped = target;
                    if (clamped < items[i].min_main) { clamped = items[i].min_main; min_viol += clamped - target; }
                    if (clamped > items[i].max_main) { clamped = items[i].max_main; max_viol += clamped - target; }
                    items[i].final_main = clamped;
                }
                double total_viol = min_viol + max_viol;
                if (fabs(total_viol) < 1e-4) break;
                for (size_t i = s; i < e; i++) {
                    if (items[i].frozen) continue;
                    if (total_viol > 0.0 && items[i].final_main <= items[i].min_main + 1e-4) items[i].frozen = true;
                    else if (total_viol < 0.0 && items[i].final_main >= items[i].max_main - 1e-4) items[i].frozen = true;
                }
            }
        }

        double lcross = 0.0;
        double lmain = gaps;
        for (size_t i = s; i < e; i++) {
            struct css_node *cn = &doc->nodes[items[i].node_idx];
            const struct css_style *cs = &cn->effective;
            lmain += items[i].final_main + items[i].margin_main_start + items[i].margin_main_end;
            struct css_len cross_prop = is_row ? cs->height : cs->width;
            double bp_cross = is_row ? border_pad_y(cs, inner_w) : border_pad_x(cs, inner_w);
            double csz = 0.0;
            if (cross_prop.kind == CSS_LEN_PX) {
                csz = resolve_border_size(cross_prop, cross_def ? cross_avail : 0.0, bp_cross, cs->box_sizing);
            } else {
                double mw = 0, mh = 0;
                if (is_row) measure_intrinsic(doc, items[i].node_idx, items[i].final_main, cross_def ? inner_h : INFINITY, &mw, &mh, next_scratch, depth + 1);
                else measure_intrinsic(doc, items[i].node_idx, cross_def ? inner_w : INFINITY, items[i].final_main, &mw, &mh, next_scratch, depth + 1);
                csz = is_row ? mh : mw;
            }
            if (csz > items[i].max_cross) csz = items[i].max_cross;
            if (csz < items[i].min_cross) csz = items[i].min_cross;
            items[i].cross_size = csz;
            double outer_c = csz + items[i].margin_cross_start + items[i].margin_cross_end;
            if (outer_c > lcross) lcross = outer_c;
        }
        if (num_lines == 1 && cross_def && !wrap) lcross = cross_avail;
        line_cross[li] = lcross;
        if (lmain > max_line_main) max_line_main = lmain;
        if (li > 0) total_cross += cross_gap;
        total_cross += lcross;
    }

    double min_cross = 0.0;
    if (!cross_def) {
        struct css_len mc = is_row ? st->min_height : st->min_width;
        double mc_ref = is_row ? doc->avail_h : doc->avail_w;
        double mc_bp = is_row ? border_pad_y(st, doc->avail_w) : border_pad_x(st, doc->avail_w);
        if (mc.kind == CSS_LEN_PX && (mc.pct == 0.0f || isfinite(mc_ref))) {
            double v = resolve_border_size(mc, mc_ref, mc_bp, st->box_sizing) - mc_bp;
            if (v > min_cross) min_cross = v;
        }
    }
    double container_main = main_def ? main_avail : max_line_main;
    double container_cross = cross_def ? cross_avail : fmax(total_cross, min_cross);
    if (num_lines == 1 && !cross_def && container_cross > line_cross[0]) {
        line_cross[0] = container_cross;
        total_cross = container_cross;
    }
    double cross_rem = container_cross - total_cross;
    double line_y_cursor = 0.0;
    double extra_line_gap = 0.0;
    if (cross_rem > 0.0 && num_lines > 0) {
        if (st->align_content == CSS_ALIGN_STRETCH) {
            double add = cross_rem / (double)num_lines;
            for (int li = 0; li < num_lines; li++) line_cross[li] += add;
        } else if (st->align_content == CSS_ALIGN_END) {
            line_y_cursor = cross_rem;
        } else if (st->align_content == CSS_ALIGN_CENTER) {
            line_y_cursor = cross_rem * 0.5;
        } else if (st->align_content == CSS_ALIGN_SPACE_BETWEEN && num_lines > 1) {
            extra_line_gap = cross_rem / (double)(num_lines - 1);
        } else if (st->align_content == CSS_ALIGN_SPACE_AROUND) {
            double step = cross_rem / (double)num_lines;
            line_y_cursor = step * 0.5;
            extra_line_gap = step;
        } else if (st->align_content == CSS_ALIGN_SPACE_EVENLY) {
            double step = cross_rem / (double)(num_lines + 1);
            line_y_cursor = step;
            extra_line_gap = step;
        }
    }

    for (int lidx = 0; lidx < num_lines; lidx++) {
        int li = wrap_rev ? (num_lines - 1 - lidx) : lidx;
        size_t s = line_start[li], e = line_end[li];
        size_t ln = e - s;
        double lcross = line_cross[li];
        double gaps = ln > 1 ? main_gap * (double)(ln - 1) : 0.0;
        double used_main = gaps;
        int auto_m_cnt = 0;
        for (size_t i = s; i < e; i++) {
            used_main += items[i].final_main + items[i].margin_main_start + items[i].margin_main_end;
            if (items[i].auto_main_start) auto_m_cnt++;
            if (items[i].auto_main_end) auto_m_cnt++;
        }
        double free_main = container_main - used_main;
        double auto_m_each = (free_main > 0.0 && auto_m_cnt > 0) ? (free_main / (double)auto_m_cnt) : 0.0;
        if (auto_m_cnt > 0 && free_main > 0.0) free_main = 0.0;

        double main_cursor = 0.0;
        double extra_gap = 0.0;
        if (free_main > 0.0 || st->justify_content == CSS_ALIGN_CENTER || st->justify_content == CSS_ALIGN_END) {
            switch (st->justify_content) {
            case CSS_ALIGN_END: main_cursor = free_main; break;
            case CSS_ALIGN_CENTER: main_cursor = free_main * 0.5; break;
            case CSS_ALIGN_SPACE_BETWEEN:
                if (ln > 1 && free_main > 0.0) extra_gap = free_main / (double)(ln - 1);
                break;
            case CSS_ALIGN_SPACE_AROUND:
                if (ln > 0 && free_main > 0.0) {
                    extra_gap = free_main / (double)ln;
                    main_cursor = extra_gap * 0.5;
                }
                break;
            case CSS_ALIGN_SPACE_EVENLY:
                if (ln > 0 && free_main > 0.0) {
                    extra_gap = free_main / (double)(ln + 1);
                    main_cursor = extra_gap;
                }
                break;
            default: break;
            }
        }

        for (size_t k = 0; k < ln; k++) {
            size_t i = is_rev ? (e - 1 - k) : (s + k);
            struct css_flex_item *it = &items[i];
            struct css_node *cn = &doc->nodes[it->node_idx];
            const struct css_style *cs = &cn->effective;

            double m_ms = it->margin_main_start + (it->auto_main_start ? auto_m_each : 0.0);
            double m_me = it->margin_main_end + (it->auto_main_end ? auto_m_each : 0.0);
            double item_main_pos = main_cursor + m_ms;
            main_cursor += m_ms + it->final_main + m_me + main_gap + extra_gap;

            uint8_t al = (cs->align_self != CSS_ALIGN_AUTO) ? cs->align_self : st->align_items;
            struct css_len cross_prop = is_row ? cs->height : cs->width;
            double item_cross = it->cross_size;
            if (al == CSS_ALIGN_STRETCH && cross_prop.kind == CSS_LEN_AUTO &&
                !it->auto_cross_start && !it->auto_cross_end) {
                double st_sz = lcross - it->margin_cross_start - it->margin_cross_end;
                if (st_sz > it->max_cross) st_sz = it->max_cross;
                if (st_sz < it->min_cross) st_sz = it->min_cross;
                item_cross = st_sz;
            }
            double cross_free = lcross - item_cross - it->margin_cross_start - it->margin_cross_end;
            double item_cross_pos = line_y_cursor + it->margin_cross_start;
            if (it->auto_cross_start && it->auto_cross_end) {
                if (cross_free > 0.0) item_cross_pos += cross_free * 0.5;
            } else if (it->auto_cross_start) {
                if (cross_free > 0.0) item_cross_pos += cross_free;
            } else if (!it->auto_cross_end) {
                if (al == CSS_ALIGN_CENTER) item_cross_pos += cross_free * 0.5;
                else if (al == CSS_ALIGN_END) item_cross_pos += cross_free;
            }

            double ix = cx + (is_row ? item_main_pos : item_cross_pos);
            double iy = cy + (is_row ? item_cross_pos : item_main_pos);
            double iw = is_row ? it->final_main : item_cross;
            double ih = is_row ? item_cross : it->final_main;
            layout_node(doc, it->node_idx, ix, iy, inner_w, inner_h,
                true, true, iw, ih, next_scratch, depth + 1);
        }
        line_y_cursor += lcross + cross_gap + extra_line_gap;
    }

    *used_w_out = is_row ? max_line_main : total_cross;
    *used_h_out = is_row ? total_cross : max_line_main;
}

static void layout_grid(struct css_doc *doc, int32_t idx,
    double cx, double cy, double inner_w, double inner_h,
    bool has_w, bool has_h, double *used_w_out, double *used_h_out,
    size_t scratch_off, int depth) {
    struct css_node *n = &doc->nodes[idx];
    const struct css_style *st = &n->effective;
    const struct css_grid_def *gd = (st->grid_slot >= 0 && st->grid_slot < CSS_MAX_GRID_DEFS) ?
        &doc->grids[st->grid_slot] : NULL;

    int ncols = (gd && gd->col_count > 0) ? (int)gd->col_count : 1;
    if (ncols > CSS_MAX_GRID_TRACKS) ncols = CSS_MAX_GRID_TRACKS;
    int explicit_rows = (gd && gd->row_count > 0) ? (int)gd->row_count : 0;
    double col_gap = css_resolve_len(st->col_gap, inner_w);
    double row_gap = css_resolve_len(st->row_gap, inner_h);

    memset(doc->grid_occ, 0, sizeof(doc->grid_occ));
    struct { int32_t node; int r, c, rs, cs; } placed[256];
    int pcount = 0;
    int nrows = explicit_rows > 0 ? explicit_rows : 1;
    int cur_r = 0, cur_c = 0;

    for (int32_t ch = n->first_child; ch >= 0 && pcount < 256; ch = doc->nodes[ch].next_sib) {
        struct css_node *cn = &doc->nodes[ch];
        if (!is_in_flow(cn)) continue;
        int cs = cn->effective.grid_col_span > 0 ? cn->effective.grid_col_span : 1;
        int rs = cn->effective.grid_row_span > 0 ? cn->effective.grid_row_span : 1;
        if (cs > ncols) cs = ncols;
        int pr = cn->effective.grid_row_start > 0 ? cn->effective.grid_row_start - 1 : -1;
        int pc = cn->effective.grid_col_start > 0 ? cn->effective.grid_col_start - 1 : -1;
        if (pr >= 0 && pc >= 0) {
            if (pc + cs > ncols) pc = ncols - cs;
            if (pr >= 255) pr = 254;
        } else {

            int r = (pr >= 0) ? pr : cur_r;
            int c = (pc >= 0) ? pc : ((pr >= 0) ? 0 : cur_c);
            while (r < 255) {
                bool fits = (c + cs <= ncols);
                for (int dr = 0; fits && dr < rs && r + dr < 256; dr++)
                    for (int dc = 0; fits && dc < cs; dc++)
                        if (doc->grid_occ[(r + dr) * 32 + (c + dc)]) fits = false;
                if (fits) break;
                if (pc >= 0) { r++; }
                else { c++; if (c + cs > ncols) { c = 0; r++; } }
            }
            pr = r; pc = c;
            cur_r = r; cur_c = c + cs;
            if (cur_c >= ncols) { cur_c = 0; cur_r++; }
        }
        for (int dr = 0; dr < rs && pr + dr < 256; dr++)
            for (int dc = 0; dc < cs && pc + dc < 32; dc++)
                doc->grid_occ[(pr + dr) * 32 + (pc + dc)] = 1;
        if (pr + rs > nrows) nrows = pr + rs;
        placed[pcount].node = ch;
        placed[pcount].r = pr; placed[pcount].c = pc;
        placed[pcount].rs = rs; placed[pcount].cs = cs;
        pcount++;
    }
    if (nrows > 64) nrows = 64;

    double col_w[CSS_MAX_GRID_TRACKS] = { 0 };
    double fixed_sum = col_gap * (double)(ncols > 1 ? ncols - 1 : 0);
    double fr_sum = 0.0;
    for (int c = 0; c < ncols; c++) {
        struct css_len tr = (gd && c < gd->col_count) ? gd->cols[c] : (struct css_len){ 1.0f, 0, CSS_LEN_FR };
        if (tr.kind == CSS_LEN_PX) {
            col_w[c] = css_resolve_len(tr, inner_w);
            fixed_sum += col_w[c];
        } else if (tr.kind == CSS_LEN_FR) {
            fr_sum += (double)tr.px;
        } else {

            double mw = 0.0;
            for (int i = 0; i < pcount; i++) {
                if (placed[i].c == c && placed[i].cs == 1) {
                    double iw = 0, ih = 0;
                    measure_intrinsic(doc, placed[i].node, inner_w, inner_h, &iw, &ih, scratch_off, depth + 1);
                    if (iw > mw) mw = iw;
                }
            }
            col_w[c] = mw;
            fixed_sum += mw;
        }
    }
    double rem_w = has_w ? fmax(0.0, inner_w - fixed_sum) : 0.0;
    for (int c = 0; c < ncols; c++) {
        struct css_len tr = (gd && c < gd->col_count) ? gd->cols[c] : (struct css_len){ 1.0f, 0, CSS_LEN_FR };
        if (tr.kind == CSS_LEN_FR && fr_sum > 0.0)
            col_w[c] = rem_w * ((double)tr.px / fr_sum);
    }
    double col_x[CSS_MAX_GRID_TRACKS];
    double xcur = 0.0;
    for (int c = 0; c < ncols; c++) { col_x[c] = xcur; xcur += col_w[c] + col_gap; }
    double total_w = ncols > 0 ? (xcur - col_gap) : 0.0;

    double row_h[64] = { 0 };
    double rfixed_sum = row_gap * (double)(nrows > 1 ? nrows - 1 : 0);
    double rfr_sum = 0.0;
    for (int r = 0; r < nrows; r++) {
        struct css_len tr = (gd && r < gd->row_count) ? gd->rows[r] : (struct css_len){ 0, 0, CSS_LEN_AUTO };
        if (tr.kind == CSS_LEN_PX) {
            row_h[r] = css_resolve_len(tr, inner_h);
            rfixed_sum += row_h[r];
        } else if (tr.kind == CSS_LEN_FR) {
            rfr_sum += (double)tr.px;
        } else {
            double mh = 0.0;
            for (int i = 0; i < pcount; i++) {
                if (placed[i].r == r && placed[i].rs == 1) {
                    double cell_w = col_w[placed[i].c];
                    for (int dc = 1; dc < placed[i].cs; dc++) cell_w += col_gap + col_w[placed[i].c + dc];
                    double iw = 0, ih = 0;
                    measure_intrinsic(doc, placed[i].node, cell_w, inner_h, &iw, &ih, scratch_off, depth + 1);
                    if (ih > mh) mh = ih;
                }
            }
            row_h[r] = mh;
            rfixed_sum += mh;
        }
    }
    double rem_h = has_h ? fmax(0.0, inner_h - rfixed_sum) : 0.0;
    for (int r = 0; r < nrows; r++) {
        struct css_len tr = (gd && r < gd->row_count) ? gd->rows[r] : (struct css_len){ 0, 0, CSS_LEN_AUTO };
        if (tr.kind == CSS_LEN_FR && rfr_sum > 0.0)
            row_h[r] = rem_h * ((double)tr.px / rfr_sum);
    }
    double row_y[64];
    double ycur = 0.0;
    for (int r = 0; r < nrows; r++) { row_y[r] = ycur; ycur += row_h[r] + row_gap; }
    double total_h = nrows > 0 ? (ycur - row_gap) : 0.0;

    for (int i = 0; i < pcount; i++) {
        int r = placed[i].r, c = placed[i].c;
        double cw = col_w[c];
        for (int dc = 1; dc < placed[i].cs && c + dc < ncols; dc++) cw += col_gap + col_w[c + dc];
        double ch = row_h[r];
        for (int dr = 1; dr < placed[i].rs && r + dr < nrows; dr++) ch += row_gap + row_h[r + dr];
        struct css_node *cn = &doc->nodes[placed[i].node];
        const struct css_style *cs = &cn->effective;
        double ml = css_resolve_len(cs->margin[3], cw);
        double mr = css_resolve_len(cs->margin[1], cw);
        double mt = css_resolve_len(cs->margin[0], cw);
        double mb = css_resolve_len(cs->margin[2], cw);
        double iw = fmax(0.0, cw - ml - mr);
        double ih = fmax(0.0, ch - mt - mb);
        double ix = cx + col_x[c] + ml;
        double iy = cy + row_y[r] + mt;
        if (st->align_items == CSS_ALIGN_CENTER || st->justify_content == CSS_ALIGN_CENTER) {
            double mw = 0, mh = 0;
            measure_intrinsic(doc, placed[i].node, iw, ih, &mw, &mh, scratch_off, depth + 1);
            if (st->justify_content == CSS_ALIGN_CENTER && cs->width.kind == CSS_LEN_AUTO && mw < iw) {
                ix += (iw - mw) * 0.5; iw = mw;
            }
            if (st->align_items == CSS_ALIGN_CENTER && cs->height.kind == CSS_LEN_AUTO && mh < ih) {
                iy += (ih - mh) * 0.5; ih = mh;
            }
        }
        layout_node(doc, placed[i].node, ix, iy, cw, ch, true, true, iw, ih, scratch_off, depth + 1);
    }
    *used_w_out = total_w;
    *used_h_out = total_h;
}

static void layout_abs_pass(struct css_doc *doc, int32_t idx,
    double cb_x, double cb_y, double cb_w, double cb_h,
    size_t scratch_off, int depth) {
    if (depth > 48) return;
    struct css_node *n = &doc->nodes[idx];
    if (!n->in_use || n->effective.display == CSS_DISP_NONE) return;
    const struct css_style *st = &n->effective;
    if (idx == doc->root || st->position != CSS_POS_STATIC) {
        double bl = (st->border_style[3] != CSS_BSTYLE_NONE) ? st->border_width[3] : 0.0;
        double br = (st->border_style[1] != CSS_BSTYLE_NONE) ? st->border_width[1] : 0.0;
        double bt = (st->border_style[0] != CSS_BSTYLE_NONE) ? st->border_width[0] : 0.0;
        double bb = (st->border_style[2] != CSS_BSTYLE_NONE) ? st->border_width[2] : 0.0;
        cb_x = n->x + bl;
        cb_y = n->y + bt;
        cb_w = fmax(0.0, n->w - bl - br);
        cb_h = fmax(0.0, n->h - bt - bb);
    }
    for (int32_t c = n->first_child; c >= 0; c = doc->nodes[c].next_sib) {
        struct css_node *cn = &doc->nodes[c];
        if (!cn->in_use || cn->effective.display == CSS_DISP_NONE) continue;
        uint8_t pos = cn->effective.position;
        if (pos != CSS_POS_ABSOLUTE && pos != CSS_POS_FIXED) {
            layout_abs_pass(doc, c, cb_x, cb_y, cb_w, cb_h, scratch_off, depth + 1);
            continue;
        }

        double bx = (pos == CSS_POS_FIXED) ? 0.0 : cb_x;
        double by = (pos == CSS_POS_FIXED) ? 0.0 : cb_y;
        double bw = (pos == CSS_POS_FIXED) ? doc->avail_w : cb_w;
        double bh = (pos == CSS_POS_FIXED) ? doc->avail_h : cb_h;

        const struct css_style *cs = &cn->effective;
        double bpx = border_pad_x(cs, bw);
        double bpy = border_pad_y(cs, bw);
        bool has_l = (cs->inset[3].kind == CSS_LEN_PX);
        bool has_r = (cs->inset[1].kind == CSS_LEN_PX);
        bool has_t = (cs->inset[0].kind == CSS_LEN_PX);
        bool has_b = (cs->inset[2].kind == CSS_LEN_PX);
        double lv = css_resolve_len(cs->inset[3], bw);
        double rv = css_resolve_len(cs->inset[1], bw);
        double tv = css_resolve_len(cs->inset[0], bh);
        double bv = css_resolve_len(cs->inset[2], bh);
        double ml = css_resolve_len(cs->margin[3], bw);
        double mr = css_resolve_len(cs->margin[1], bw);
        double mt = css_resolve_len(cs->margin[0], bw);
        double mb = css_resolve_len(cs->margin[2], bw);

        double iw = 0, ih = 0;
        bool def_w = false, def_h = false;
        if (cs->width.kind == CSS_LEN_PX) {
            iw = resolve_border_size(cs->width, bw, bpx, cs->box_sizing);
            def_w = true;
        } else if (has_l && has_r) {
            iw = fmax(bpx, bw - lv - rv - ml - mr);
            def_w = true;
        }
        if (cs->height.kind == CSS_LEN_PX) {
            ih = resolve_border_size(cs->height, bh, bpy, cs->box_sizing);
            def_h = true;
        } else if (has_t && has_b) {
            ih = fmax(bpy, bh - tv - bv - mt - mb);
            def_h = true;
        }
        if (!def_w || !def_h) {
            double mw = 0, mh = 0;
            measure_intrinsic(doc, c, def_w ? iw : bw, def_h ? ih : bh, &mw, &mh, scratch_off, depth + 1);
            if (!def_w) iw = mw;
            if (!def_h) ih = mh;
        }
        iw = clamp_size(iw, cs->min_width, cs->max_width, bw, bpx, cs->box_sizing);
        ih = clamp_size(ih, cs->min_height, cs->max_height, bh, bpy, cs->box_sizing);

        double px = bx;
        if (has_l && has_r && cs->margin[3].kind == CSS_LEN_AUTO && cs->margin[1].kind == CSS_LEN_AUTO)
            px = bx + lv + (bw - lv - rv - iw) * 0.5;
        else if (has_l) px = bx + lv + ml;
        else if (has_r) px = bx + bw - rv - mr - iw;
        else px = bx + ml;

        double py = by;
        if (has_t && has_b && cs->margin[0].kind == CSS_LEN_AUTO && cs->margin[2].kind == CSS_LEN_AUTO)
            py = by + tv + (bh - tv - bv - ih) * 0.5;
        else if (has_t) py = by + tv + mt;
        else if (has_b) py = by + bh - bv - mb - ih;
        else py = by + mt;

        layout_node(doc, c, px, py, bw, bh, true, true, iw, ih, scratch_off, depth + 1);
        layout_abs_pass(doc, c, cb_x, cb_y, cb_w, cb_h, scratch_off, depth + 1);
    }
}

static void shift_subtree(struct css_doc *doc, int32_t idx, double dx, double dy) {
    if (fabs(dx) < 1e-6 && fabs(dy) < 1e-6) return;
    struct css_node *n = &doc->nodes[idx];
    n->x += dx; n->y += dy;
    n->cx += dx; n->cy += dy;
    for (int32_t c = n->first_child; c >= 0; c = doc->nodes[c].next_sib) {
        if (doc->nodes[c].in_use && doc->nodes[c].effective.position != CSS_POS_FIXED)
            shift_subtree(doc, c, dx, dy);
    }
}

static void layout_node(struct css_doc *doc, int32_t idx,
    double x, double y, double avail_w, double avail_h,
    bool def_w, bool def_h, double fixed_w, double fixed_h,
    size_t scratch_off, int depth) {
    struct css_node *n = &doc->nodes[idx];
    if (!n->in_use || depth > 48) return;
    const struct css_style *st = &n->effective;

    if (st->display == CSS_DISP_NONE) {
        n->x = x; n->y = y; n->w = 0; n->h = 0;
        n->cx = x; n->cy = y; n->cw = 0; n->ch = 0;
        n->dirty &= ~(CSS_DIRTY_LAYOUT | CSS_DIRTY_SUBTREE_LAYOUT);
        n->layout_valid = true;
        return;
    }

    if (n->layout_valid && !(n->dirty & (CSS_DIRTY_LAYOUT | CSS_DIRTY_SUBTREE_LAYOUT)) &&
        fabs(n->last_avail_w - (def_w ? fixed_w : avail_w)) < 1e-4 &&
        fabs(n->last_avail_h - (def_h ? fixed_h : avail_h)) < 1e-4) {
        if (fabs(n->x - x) > 1e-4 || fabs(n->y - y) > 1e-4)
            shift_subtree(doc, idx, x - n->x, y - n->y);
        return;
    }

    doc->stats.relaid_last++;
    double pl = css_resolve_len(st->padding[3], avail_w);
    double pr = css_resolve_len(st->padding[1], avail_w);
    double pt = css_resolve_len(st->padding[0], avail_w);
    double pb = css_resolve_len(st->padding[2], avail_w);
    double bl = (st->border_style[3] != CSS_BSTYLE_NONE) ? st->border_width[3] : 0.0;
    double br = (st->border_style[1] != CSS_BSTYLE_NONE) ? st->border_width[1] : 0.0;
    double bt = (st->border_style[0] != CSS_BSTYLE_NONE) ? st->border_width[0] : 0.0;
    double bb = (st->border_style[2] != CSS_BSTYLE_NONE) ? st->border_width[2] : 0.0;
    double bpx = pl + pr + bl + br;
    double bpy = pt + pb + bt + bb;

    double w = 0.0, h = 0.0;
    bool has_w = def_w;
    bool has_h = def_h;
    if (def_w) {
        w = fixed_w;
    } else if (st->width.kind == CSS_LEN_PX && (st->width.pct == 0.0f || isfinite(avail_w))) {
        w = resolve_border_size(st->width, avail_w, bpx, st->box_sizing);
        has_w = true;
    } else if (isfinite(avail_w) &&
               (st->display == CSS_DISP_BLOCK || st->display == CSS_DISP_FLEX || st->display == CSS_DISP_GRID)) {
        double ml = css_resolve_len(st->margin[3], avail_w);
        double mr = css_resolve_len(st->margin[1], avail_w);
        w = fmax(bpx, avail_w - ml - mr);
        has_w = true;
    } else {
        double mw = 0, mh = 0;
        measure_intrinsic(doc, idx, avail_w, avail_h, &mw, &mh, scratch_off, depth + 1);
        w = mw;
    }
    w = clamp_size(w, st->min_width, st->max_width, avail_w, bpx, st->box_sizing);

    if (def_h) {
        h = fixed_h;
    } else if (st->height.kind == CSS_LEN_PX && (st->height.pct == 0.0f || isfinite(avail_h))) {
        h = resolve_border_size(st->height, avail_h, bpy, st->box_sizing);
        has_h = true;
    } else if (st->aspect_ratio > 0.0f && has_w) {
        h = (w - bpx) / (double)st->aspect_ratio + bpy;
        has_h = true;
    }
    if (has_h) h = clamp_size(h, st->min_height, st->max_height, avail_h, bpy, st->box_sizing);

    double cx = x + bl + pl;
    double cy = y + bt + pt;
    double cw = fmax(0.0, w - bpx);
    double ch_in = has_h ? fmax(0.0, h - bpy) : 0.0;

    double content_w = 0.0, content_h = 0.0;
    if (n->text && n->text[0]) {
        measure_text_raw(doc, st, n->text, cw > 0 ? cw : avail_w, &content_w, &content_h);
    }

    if (st->display == CSS_DISP_FLEX || st->display == CSS_DISP_INLINE_FLEX) {
        double fw = 0, fh = 0;
        layout_flex(doc, idx, cx, cy, cw, ch_in, has_w, has_h, &fw, &fh, scratch_off, depth);
        if (fw > content_w) content_w = fw;
        if (fh > content_h) content_h = fh;
    } else if (st->display == CSS_DISP_GRID) {
        double gw = 0, gh = 0;
        layout_grid(doc, idx, cx, cy, cw, ch_in, has_w, has_h, &gw, &gh, scratch_off, depth);
        if (gw > content_w) content_w = gw;
        if (gh > content_h) content_h = gh;
    } else {

        double cur_y = cy + content_h;
        for (int32_t c = n->first_child; c >= 0; c = doc->nodes[c].next_sib) {
            struct css_node *cn = &doc->nodes[c];
            if (!is_in_flow(cn)) continue;
            const struct css_style *cs = &cn->effective;
            double ml = css_resolve_len(cs->margin[3], cw);
            double mr = css_resolve_len(cs->margin[1], cw);
            double mt = css_resolve_len(cs->margin[0], cw);
            double mb = css_resolve_len(cs->margin[2], cw);

            double child_x = cx + ml;
            bool auto_l = (cs->margin[3].kind == CSS_LEN_AUTO);
            bool auto_r = (cs->margin[1].kind == CSS_LEN_AUTO);
            if ((auto_l || auto_r) && cs->width.kind == CSS_LEN_PX) {
                double cbpx = border_pad_x(cs, cw);
                double bw = clamp_size(resolve_border_size(cs->width, cw, cbpx, cs->box_sizing),
                    cs->min_width, cs->max_width, cw, cbpx, cs->box_sizing);
                double rem = fmax(0.0, cw - bw);
                if (auto_l && auto_r) child_x = cx + rem * 0.5;
                else if (auto_l) child_x = cx + rem - mr;
            }
            layout_node(doc, c, child_x, cur_y + mt, cw, has_h ? ch_in : avail_h,
                false, false, 0, 0, scratch_off, depth + 1);
            cur_y = cn->y + cn->h + mb;
            if (cn->x + cn->w - cx > content_w) content_w = cn->x + cn->w - cx;
        }
        content_h = cur_y - cy;
    }

    if (!has_w) {
        w = clamp_size(content_w + bpx, st->min_width, st->max_width, avail_w, bpx, st->box_sizing);
        cw = fmax(0.0, w - bpx);
    }
    if (!has_h) {
        h = clamp_size(content_h + bpy, st->min_height, st->max_height, avail_h, bpy, st->box_sizing);
        ch_in = fmax(0.0, h - bpy);
    }

    n->x = x; n->y = y; n->w = w; n->h = h;
    n->cx = cx; n->cy = cy; n->cw = cw; n->ch = ch_in;
    n->last_avail_w = def_w ? fixed_w : avail_w;
    n->last_avail_h = def_h ? fixed_h : avail_h;

    if (st->position == CSS_POS_RELATIVE) {
        double dx = 0.0, dy = 0.0;
        if (st->inset[3].kind == CSS_LEN_PX) dx = css_resolve_len(st->inset[3], avail_w);
        else if (st->inset[1].kind == CSS_LEN_PX) dx = -css_resolve_len(st->inset[1], avail_w);
        if (st->inset[0].kind == CSS_LEN_PX) dy = css_resolve_len(st->inset[0], avail_h);
        else if (st->inset[2].kind == CSS_LEN_PX) dy = -css_resolve_len(st->inset[2], avail_h);
        if (fabs(dx) > 1e-6 || fabs(dy) > 1e-6) shift_subtree(doc, idx, dx, dy);
    }

    n->dirty &= ~(CSS_DIRTY_LAYOUT | CSS_DIRTY_SUBTREE_LAYOUT);
    n->layout_valid = true;
}

void css_layout_tree(struct css_doc *doc, double avail_w, double avail_h,
    bool definite_w, bool definite_h) {
    doc->stats.relaid_last = 0;
    doc->avail_w = avail_w;
    doc->avail_h = avail_h;
    doc->definite_w = definite_w;
    doc->definite_h = definite_h;
    doc->has_layout_size = true;
    if (doc->root < 0) return;
    const struct css_style *rst = &doc->nodes[doc->root].effective;
    double ref_w = isfinite(avail_w) ? avail_w : doc->media.width;
    double ml = css_resolve_len(rst->margin[3], ref_w);
    double mr = css_resolve_len(rst->margin[1], ref_w);
    double mt = css_resolve_len(rst->margin[0], ref_w);
    double mb = css_resolve_len(rst->margin[2], ref_w);
    double pass_w = definite_w ? avail_w : INFINITY;
    double pass_h = definite_h ? fmax(0.0, avail_h - mt - mb) : INFINITY;
    layout_node(doc, doc->root, ml, mt, pass_w, pass_h,
        false, definite_h, 0, definite_h ? pass_h : 0, 0, 0);
    if (!definite_w && isfinite(avail_w) && avail_w > 0.0 &&
        doc->nodes[doc->root].w + ml + mr > avail_w + 0.5) {
        double clamped_w = fmax(0.0, avail_w - ml - mr);
        doc->nodes[doc->root].dirty |= CSS_DIRTY_LAYOUT;
        layout_node(doc, doc->root, ml, mt, avail_w, pass_h,
            true, definite_h, clamped_w, definite_h ? pass_h : 0, 0, 0);
    }
    layout_abs_pass(doc, doc->root, 0.0, 0.0,
        definite_w ? avail_w : (doc->nodes[doc->root].x + doc->nodes[doc->root].w + mr),
        definite_h ? avail_h : (doc->nodes[doc->root].y + doc->nodes[doc->root].h + mb), 0, 0);
}
