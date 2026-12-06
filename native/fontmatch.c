#include "fontmatch.h"

#include FT_SFNT_NAMES_H
#include FT_TRUETYPE_IDS_H
#include FT_TRUETYPE_TABLES_H
#include FT_MULTIPLE_MASTERS_H

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define FM_MAX_FAMILIES 4
#define FM_MAX_TARGETS 96
#define FM_MAX_TESTS 4
#define FM_MAX_EXPAND 256
#define FM_MAX_INCLUDE_DEPTH 8
#define FM_MAX_DIR_DEPTH 16
#define FM_MAX_XML_SIZE (2 * 1024 * 1024)
#define FM_MAX_FONTS 65536

enum { FM_GENERIC_NONE = 0, FM_GENERIC_SERIF, FM_GENERIC_SANS, FM_GENERIC_MONO, FM_GENERIC_EMOJI };
enum { FM_RULE_ALIAS_PREFER = 0, FM_RULE_ALIAS_ACCEPT, FM_RULE_ALIAS_DEFAULT, FM_RULE_MATCH_FAMILY };
enum { FM_QUAL_ANY = 0, FM_QUAL_ALL };
enum { FM_CMP_EQ = 0, FM_CMP_NOT_EQ, FM_CMP_CONTAINS, FM_CMP_NOT_CONTAINS };
enum { FM_EDIT_ASSIGN = 0, FM_EDIT_PREPEND, FM_EDIT_PREPEND_FIRST, FM_EDIT_APPEND, FM_EDIT_APPEND_LAST };
enum {
    FM_SET_AA = 1 << 0, FM_SET_HINT = 1 << 1, FM_SET_AUTOHINT = 1 << 2,
    FM_SET_BITMAP = 1 << 3, FM_SET_HSTYLE = 1 << 4, FM_SET_RGBA = 1 << 5, FM_SET_LCD = 1 << 6
};

struct fm_range { uint32_t lo, hi; };

struct fm_font {
    char *file;
    int index;
    char *families[FM_MAX_FAMILIES];
    int family_count, weight, slant, width, generic, scan_order;
    bool color, variable, ranges_loaded;
    struct fm_range *ranges;
    int range_count;
};

struct fm_test { int qual, cmp; char *value; };
struct fm_rule {
    int kind, test_count, edit_mode, target_count;
    char *src;
    struct fm_test *tests;
    char **targets;
};
struct fm_ino { dev_t dev; ino_t ino; };
struct fm_render_track { struct fm_render_cfg cfg; uint8_t set; };
struct fm_kv { const char *k; int v; };
struct fm_attr { char name[32], val[256]; };

static struct fm_font *fm_fonts;
static int fm_font_count, fm_font_cap;
static struct fm_rule *fm_rules;
static int fm_rule_count, fm_rule_cap;
static char **fm_dirs;
static int fm_dir_count, fm_dir_cap;
static struct fm_ino *fm_seen_files, *fm_seen_dirs;
static int fm_seen_file_count, fm_seen_file_cap, fm_seen_dir_count, fm_seen_dir_cap;
static struct fm_render_track fm_pattern_render, fm_font_render;
static struct fm_render_cfg fm_effective_render;
static bool fm_ready;

static bool fm_grow(void **arr, int *cap, int init, size_t elem)
{
    int ncap = *cap ? *cap * 2 : init;
    void *next = realloc(*arr, (size_t)ncap * elem);
    if (!next) return false;
    *arr = next;
    *cap = ncap;
    return true;
}

static void fm_copy_str(char *dst, size_t dst_sz, const char *src)
{
    if (!dst || !dst_sz) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= dst_sz) n = dst_sz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool fm_strcasestr(const char *hay, const char *needle)
{
    return hay && needle && *needle && strcasestr(hay, needle) != NULL;
}

static void fm_trim(char *s)
{
    size_t start = 0;
    while (s[start] && isspace((unsigned char)s[start])) start++;
    size_t len = strlen(s + start);
    while (len > 0 && isspace((unsigned char)s[start + len - 1])) len--;
    if (start > 0) memmove(s, s + start, len);
    s[len] = '\0';
}

static int fm_lookup_ci(const struct fm_kv *tab, size_t n, const char *val, int fallback)
{
    for (size_t i = 0; i < n; i++)
        if (!strcasecmp(val, tab[i].k)) return tab[i].v;
    return fallback;
}

static void fm_free_strv(char **v, int n)
{
    for (int i = 0; i < n; i++) free(v[i]);
}

static bool fm_ino_add(struct fm_ino **arr, int *count, int *cap, dev_t dev, ino_t ino)
{
    for (int i = 0; i < *count; i++)
        if ((*arr)[i].dev == dev && (*arr)[i].ino == ino) return false;
    if (*count >= *cap && !fm_grow((void **)arr, cap, 64, sizeof(**arr))) return false;
    (*arr)[(*count)++] = (struct fm_ino){ dev, ino };
    return true;
}

static void fm_add_dir(const char *path)
{
    if (!path || !*path) return;
    for (int i = 0; i < fm_dir_count; i++)
        if (!strcmp(fm_dirs[i], path)) return;
    if (fm_dir_count >= fm_dir_cap && !fm_grow((void **)&fm_dirs, &fm_dir_cap, 32, sizeof(*fm_dirs)))
        return;
    char *copy = strdup(path);
    if (copy) fm_dirs[fm_dir_count++] = copy;
}

static struct fm_rule *fm_rule_push(void)
{
    if (fm_rule_count >= fm_rule_cap &&
        !fm_grow((void **)&fm_rules, &fm_rule_cap, 128, sizeof(*fm_rules)))
        return NULL;
    struct fm_rule *r = &fm_rules[fm_rule_count++];
    memset(r, 0, sizeof(*r));
    return r;
}

static void fm_add_alias_rule(int kind, const char *src, char *const *targets, int count)
{
    if (!src || !*src || count <= 0) return;
    struct fm_rule *r = fm_rule_push();
    if (!r) return;
    int n = count < FM_MAX_TARGETS ? count : FM_MAX_TARGETS;
    r->kind = kind;
    r->src = strdup(src);
    r->targets = r->src ? calloc((size_t)n, sizeof(*r->targets)) : NULL;
    if (!r->targets) { free(r->src); fm_rule_count--; return; }
    for (int i = 0; i < n; i++)
        if (targets[i] && *targets[i]) {
            char *dup = strdup(targets[i]);
            if (dup) r->targets[r->target_count++] = dup;
        }
    if (!r->target_count) { free(r->targets); free(r->src); fm_rule_count--; }
    else if (r->target_count < n) {
        char **shrunk = realloc(r->targets, (size_t)r->target_count * sizeof(*r->targets));
        if (shrunk) r->targets = shrunk;
    }
}

static bool fm_resolve_path(const char *raw, const char *prefix, const char *base_file,
    bool is_config, char *out, size_t out_sz)
{
    if (!raw || !*raw || !out_sz) return false;
    char tmp[PATH_MAX];
    fm_copy_str(tmp, sizeof(tmp), raw);
    fm_trim(tmp);
    if (!tmp[0]) return false;

    int n = -1;
    if (prefix && !strcmp(prefix, "xdg")) {
        const char *xdg = getenv(is_config ? "XDG_CONFIG_HOME" : "XDG_DATA_HOME");
        if (xdg && *xdg) n = snprintf(out, out_sz, "%s/%s", xdg, tmp);
        else {
            const char *home = getenv("HOME");
            if (!home || !*home) return false;
            n = snprintf(out, out_sz, "%s/%s/%s", home, is_config ? ".config" : ".local/share", tmp);
        }
    } else if (base_file && ((prefix && !strcmp(prefix, "relative")) ||
                             (tmp[0] != '/' && !(tmp[0] == '~' && (tmp[1] == '/' || !tmp[1]))))) {
        const char *slash = strrchr(base_file, '/');
        n = slash ? snprintf(out, out_sz, "%.*s/%s", (int)(slash - base_file), base_file, tmp)
                  : snprintf(out, out_sz, "%s", tmp);
    } else if (tmp[0] == '~' && (tmp[1] == '/' || !tmp[1])) {
        const char *home = getenv("HOME");
        if (!home || !*home) return false;
        n = snprintf(out, out_sz, "%s%s", home, tmp + 1);
    } else {
        n = snprintf(out, out_sz, "%s", tmp);
    }
    return n > 0 && (size_t)n < out_sz;
}

static void fm_decode_xml(const char *src, size_t len, char *dst, size_t dst_sz)
{
    static const struct { const char *n; size_t l; char c; } ents[] = {
        { "amp", 3, '&' }, { "lt", 2, '<' }, { "gt", 2, '>' }, { "quot", 4, '"' }, { "apos", 4, '\'' }
    };
    size_t out = 0;
    for (size_t i = 0; i < len && out + 1 < dst_sz; ) {
        if (src[i] == '&') {
            const char *semi = memchr(src + i, ';', len - i);
            if (semi && (size_t)(semi - (src + i)) <= 10) {
                size_t elen = (size_t)(semi - (src + i + 1));
                const char *ent = src + i + 1;
                bool matched = false;
                for (size_t e = 0; e < sizeof(ents) / sizeof(ents[0]); e++)
                    if (elen == ents[e].l && !memcmp(ent, ents[e].n, elen)) {
                        dst[out++] = ents[e].c; matched = true; break;
                    }
                if (!matched && elen >= 2 && ent[0] == '#') {
                    unsigned long cp = (ent[1] == 'x' || ent[1] == 'X')
                        ? strtoul(ent + 2, NULL, 16) : strtoul(ent + 1, NULL, 10);
                    if (cp > 0 && cp < 0x80) dst[out++] = (char)cp;
                }
                i = (size_t)(semi - src) + 1;
                continue;
            }
        }
        dst[out++] = src[i++];
    }
    dst[out] = '\0';
}

static const char *fm_attr_get(const struct fm_attr *attrs, int count, const char *name)
{
    for (int i = 0; i < count; i++)
        if (!strcmp(attrs[i].name, name)) return attrs[i].val;
    return NULL;
}

static void fm_apply_render_edit(struct fm_render_track *tr, const char *name,
    const char *mode, const char *val)
{
    if (!name || !val || !*val) return;
    bool assign = !mode || !strcmp(mode, "assign") || !strcmp(mode, "assign_replace") ||
                  !strcmp(mode, "prepend") || !strcmp(mode, "prepend_first");
    if (!strcmp(name, "antialias")) {
        if (assign || !(tr->set & FM_SET_AA)) {
            tr->cfg.antialias = strcasecmp(val, "false") != 0 && strcmp(val, "0") != 0;
            tr->set |= FM_SET_AA;
        }
    } else if (!strcmp(name, "hinting")) {
        if (assign || !(tr->set & FM_SET_HINT)) {
            tr->cfg.hinting = strcasecmp(val, "false") != 0 && strcmp(val, "0") != 0;
            tr->set |= FM_SET_HINT;
        }
    } else if (!strcmp(name, "autohint")) {
        if (assign || !(tr->set & FM_SET_AUTOHINT)) {
            tr->cfg.autohint = !strcasecmp(val, "true") || !strcmp(val, "1");
            tr->set |= FM_SET_AUTOHINT;
        }
    } else if (!strcmp(name, "embeddedbitmap")) {
        if (assign || !(tr->set & FM_SET_BITMAP)) {
            tr->cfg.embedded_bitmap = !strcasecmp(val, "true") || !strcmp(val, "1");
            tr->set |= FM_SET_BITMAP;
        }
    } else if (!strcmp(name, "hintstyle")) {
        static const struct fm_kv hs[] = {
            { "hintnone", FM_HINT_NONE }, { "0", FM_HINT_NONE },
            { "hintslight", FM_HINT_SLIGHT }, { "1", FM_HINT_SLIGHT },
            { "hintmedium", FM_HINT_MEDIUM }, { "2", FM_HINT_MEDIUM },
            { "hintfull", FM_HINT_FULL }, { "3", FM_HINT_FULL }
        };
        if (assign || !(tr->set & FM_SET_HSTYLE)) {
            tr->cfg.hint_style = fm_lookup_ci(hs, sizeof(hs) / sizeof(hs[0]), val, tr->cfg.hint_style);
            tr->set |= FM_SET_HSTYLE;
        }
    } else if (!strcmp(name, "rgba")) {
        static const struct fm_kv rg[] = {
            { "rgb", FM_RGBA_RGB }, { "bgr", FM_RGBA_BGR }, { "vrgb", FM_RGBA_VRGB },
            { "vbgr", FM_RGBA_VBGR }, { "none", FM_RGBA_NONE }
        };
        if (assign || !(tr->set & FM_SET_RGBA)) {
            tr->cfg.rgba = fm_lookup_ci(rg, sizeof(rg) / sizeof(rg[0]), val, FM_RGBA_UNKNOWN);
            tr->set |= FM_SET_RGBA;
        }
    } else if (!strcmp(name, "lcdfilter")) {
        static const struct fm_kv lf[] = {
            { "lcdnone", FM_LCD_NONE }, { "lcdlight", FM_LCD_LIGHT }, { "lcdlegacy", FM_LCD_LEGACY }
        };
        if (assign || !(tr->set & FM_SET_LCD)) {
            tr->cfg.lcd_filter = fm_lookup_ci(lf, sizeof(lf) / sizeof(lf[0]), val, FM_LCD_DEFAULT);
            tr->set |= FM_SET_LCD;
        }
    }
}

static void fm_parse_conf_path(const char *path, int depth);

static void fm_parse_conf_dir(const char *dir_path, int depth)
{
    struct dirent **namelist = NULL;
    int n = scandir(dir_path, &namelist, NULL, alphasort);
    if (n < 0) return;
    for (int i = 0; i < n; i++) {
        const char *name = namelist[i]->d_name;
        size_t len = strlen(name);
        if (name[0] != '.' && len > 5 && !strcmp(name + len - 5, ".conf")) {
            char child[PATH_MAX];
            int cn = snprintf(child, sizeof(child), "%s/%s", dir_path, name);
            if (cn > 0 && (size_t)cn < sizeof(child)) fm_parse_conf_path(child, depth + 1);
        }
        free(namelist[i]);
    }
    free(namelist);
}

static void fm_parse_conf_xml(const char *buf, size_t len, const char *cur_file, int depth)
{
    bool in_alias = false, in_match = false, in_test = false, in_edit = false;
    bool in_dir = false, in_include = false, want_text = false;
    bool match_valid_family = true, match_has_fam_edit = false;
    int alias_section = 0, alias_n[3] = { 0, 0, 0 };
    int match_target = 0, match_total_tests = 0, match_test_n = 0;
    int match_fam_edit_mode = FM_EDIT_ASSIGN, match_fam_target_n = 0;
    int test_qual = FM_QUAL_ANY, test_cmp = FM_CMP_EQ;
    char alias_src[128] = "", test_name[32] = "", edit_name[32] = "", edit_mode[32] = "";
    char dir_prefix[32] = "", inc_prefix[32] = "", text_tag[32] = "", text_buf[PATH_MAX];
    char *alias_lists[3][FM_MAX_TARGETS], *match_fam_targets[FM_MAX_TARGETS];
    struct fm_test match_tests[FM_MAX_TESTS];
    size_t text_len = 0, pos = 0;

    while (pos < len) {
        if (buf[pos] != '<') {
            size_t start = pos;
            while (pos < len && buf[pos] != '<') pos++;
            if (want_text) {
                size_t chunk = pos - start;
                if (text_len + chunk >= sizeof(text_buf)) chunk = sizeof(text_buf) - 1 - text_len;
                if (chunk > 0) { memcpy(text_buf + text_len, buf + start, chunk); text_len += chunk; }
            }
            continue;
        }
        if (pos + 4 <= len && !memcmp(buf + pos, "<!--", 4)) {
            const char *end = memmem(buf + pos + 4, len - (pos + 4), "-->", 3);
            pos = end ? (size_t)(end - buf) + 3 : len;
            continue;
        }
        if (pos + 2 <= len && (buf[pos + 1] == '?' || buf[pos + 1] == '!')) {
            const char *end = memchr(buf + pos + 2, '>', len - (pos + 2));
            pos = end ? (size_t)(end - buf) + 1 : len;
            continue;
        }
        pos++;
        bool closing = (pos < len && buf[pos] == '/');
        if (closing) pos++;
        while (pos < len && isspace((unsigned char)buf[pos])) pos++;
        size_t tstart = pos;
        while (pos < len && !isspace((unsigned char)buf[pos]) && buf[pos] != '>' && buf[pos] != '/')
            pos++;
        char tag[32];
        size_t tlen = pos - tstart;
        if (tlen >= sizeof(tag)) tlen = sizeof(tag) - 1;
        memcpy(tag, buf + tstart, tlen);
        tag[tlen] = '\0';

        struct fm_attr attrs[8];
        int attr_n = 0;
        bool self_close = false;
        while (pos < len && buf[pos] != '>') {
            while (pos < len && isspace((unsigned char)buf[pos])) pos++;
            if (pos >= len || buf[pos] == '>') break;
            if (buf[pos] == '/') { self_close = true; pos++; continue; }
            size_t kstart = pos;
            while (pos < len && buf[pos] != '=' && !isspace((unsigned char)buf[pos]) &&
                   buf[pos] != '>' && buf[pos] != '/')
                pos++;
            size_t klen = pos - kstart;
            while (pos < len && isspace((unsigned char)buf[pos])) pos++;
            char val[256] = "";
            if (pos < len && buf[pos] == '=') {
                pos++;
                while (pos < len && isspace((unsigned char)buf[pos])) pos++;
                if (pos < len && (buf[pos] == '"' || buf[pos] == '\'')) {
                    char q = buf[pos++];
                    size_t vstart = pos;
                    while (pos < len && buf[pos] != q) pos++;
                    fm_decode_xml(buf + vstart, pos - vstart, val, sizeof(val));
                    if (pos < len && buf[pos] == q) pos++;
                }
            }
            if (attr_n < 8 && klen > 0 && klen < sizeof(attrs[0].name)) {
                memcpy(attrs[attr_n].name, buf + kstart, klen);
                attrs[attr_n].name[klen] = '\0';
                fm_copy_str(attrs[attr_n].val, sizeof(attrs[attr_n].val), val);
                attr_n++;
            }
        }
        if (pos < len && buf[pos] == '>') pos++;

        if (!closing) {
            want_text = false;
            if (self_close) continue;
            if (!strcmp(tag, "dir")) {
                in_dir = true;
                fm_copy_str(dir_prefix, sizeof(dir_prefix), fm_attr_get(attrs, attr_n, "prefix"));
                want_text = true; fm_copy_str(text_tag, sizeof(text_tag), "dir"); text_len = 0;
            } else if (!strcmp(tag, "include")) {
                in_include = true;
                fm_copy_str(inc_prefix, sizeof(inc_prefix), fm_attr_get(attrs, attr_n, "prefix"));
                want_text = true; fm_copy_str(text_tag, sizeof(text_tag), "include"); text_len = 0;
            } else if (!strcmp(tag, "alias")) {
                for (int s = 0; s < 3; s++) { fm_free_strv(alias_lists[s], alias_n[s]); alias_n[s] = 0; }
                in_alias = true; alias_section = 0; alias_src[0] = '\0';
            } else if (in_alias) {
                if (!strcmp(tag, "prefer")) alias_section = 1;
                else if (!strcmp(tag, "accept")) alias_section = 2;
                else if (!strcmp(tag, "default")) alias_section = 3;
                else if (!strcmp(tag, "family")) {
                    want_text = true; fm_copy_str(text_tag, sizeof(text_tag), "family"); text_len = 0;
                }
            } else if (!strcmp(tag, "match")) {
                for (int i = 0; i < match_test_n; i++) free(match_tests[i].value);
                fm_free_strv(match_fam_targets, match_fam_target_n);
                in_match = true;
                const char *t = fm_attr_get(attrs, attr_n, "target");
                match_target = (t && !strcmp(t, "font")) ? 1 : (t && !strcmp(t, "scan")) ? 2 : 0;
                match_valid_family = (match_target == 0);
                match_total_tests = match_test_n = match_fam_target_n = 0;
                match_has_fam_edit = false;
            } else if (in_match && !strcmp(tag, "test")) {
                in_test = true;
                match_total_tests++;
                const char *q = fm_attr_get(attrs, attr_n, "qual");
                const char *c = fm_attr_get(attrs, attr_n, "compare");
                fm_copy_str(test_name, sizeof(test_name), fm_attr_get(attrs, attr_n, "name"));
                test_qual = (q && !strcmp(q, "all")) ? FM_QUAL_ALL : FM_QUAL_ANY;
                if (!c || !strcmp(c, "eq")) test_cmp = FM_CMP_EQ;
                else if (!strcmp(c, "not_eq")) test_cmp = FM_CMP_NOT_EQ;
                else if (!strcmp(c, "contains")) test_cmp = FM_CMP_CONTAINS;
                else if (!strcmp(c, "not_contains")) test_cmp = FM_CMP_NOT_CONTAINS;
                else match_valid_family = false;
                if (strcmp(test_name, "family") != 0) match_valid_family = false;
            } else if (in_match && !strcmp(tag, "edit")) {
                in_edit = true;
                const char *m = fm_attr_get(attrs, attr_n, "mode");
                fm_copy_str(edit_name, sizeof(edit_name), fm_attr_get(attrs, attr_n, "name"));
                fm_copy_str(edit_mode, sizeof(edit_mode), m ? m : "assign");
                if (!strcmp(edit_name, "family")) {
                    if (match_has_fam_edit) edit_name[0] = '\0';
                    else {
                        match_has_fam_edit = true;
                        if (!strcmp(edit_mode, "prepend_first")) match_fam_edit_mode = FM_EDIT_PREPEND_FIRST;
                        else if (!strcmp(edit_mode, "prepend")) match_fam_edit_mode = FM_EDIT_PREPEND;
                        else if (!strcmp(edit_mode, "append")) match_fam_edit_mode = FM_EDIT_APPEND;
                        else if (!strcmp(edit_mode, "append_last")) match_fam_edit_mode = FM_EDIT_APPEND_LAST;
                        else match_fam_edit_mode = FM_EDIT_ASSIGN;
                    }
                }
            } else if ((in_test || in_edit) && (!strcmp(tag, "string") || !strcmp(tag, "bool") ||
                       !strcmp(tag, "const") || !strcmp(tag, "int"))) {
                want_text = true; fm_copy_str(text_tag, sizeof(text_tag), tag); text_len = 0;
            }
        } else {
            if (want_text && !strcmp(tag, text_tag)) {
                char decoded[PATH_MAX], resolved[PATH_MAX];
                fm_decode_xml(text_buf, text_len, decoded, sizeof(decoded));
                fm_trim(decoded);
                want_text = false;
                if (in_dir && !strcmp(tag, "dir")) {
                    if (fm_resolve_path(decoded, dir_prefix, cur_file, false, resolved, sizeof(resolved)))
                        fm_add_dir(resolved);
                    in_dir = false;
                } else if (in_include && !strcmp(tag, "include")) {
                    if (fm_resolve_path(decoded, inc_prefix, cur_file, true, resolved, sizeof(resolved)))
                        fm_parse_conf_path(resolved, depth + 1);
                    in_include = false;
                } else if (in_alias && !strcmp(tag, "family") && decoded[0]) {
                    if (alias_section == 0 && !alias_src[0])
                        fm_copy_str(alias_src, sizeof(alias_src), decoded);
                    else if (alias_section >= 1 && alias_section <= 3 && alias_n[alias_section - 1] < FM_MAX_TARGETS) {
                        char *d = strdup(decoded);
                        if (d) alias_lists[alias_section - 1][alias_n[alias_section - 1]++] = d;
                    }
                } else if (in_test && !strcmp(tag, "string") && decoded[0]) {
                    if (match_valid_family && match_test_n < FM_MAX_TESTS) {
                        char *d = strdup(decoded);
                        if (d) match_tests[match_test_n++] = (struct fm_test){ test_qual, test_cmp, d };
                    } else match_valid_family = false;
                } else if (in_edit && decoded[0]) {
                    if (!strcmp(edit_name, "family") && !strcmp(tag, "string")) {
                        if (match_fam_target_n < FM_MAX_TARGETS) {
                            char *d = strdup(decoded);
                            if (d) match_fam_targets[match_fam_target_n++] = d;
                        }
                    } else if (match_total_tests == 0 && match_target != 2) {
                        fm_apply_render_edit(match_target == 1 ? &fm_font_render : &fm_pattern_render,
                            edit_name, edit_mode, decoded);
                    }
                }
            }
            if (!strcmp(tag, "dir")) in_dir = false;
            else if (!strcmp(tag, "include")) in_include = false;
            else if (!strcmp(tag, "prefer") || !strcmp(tag, "accept") || !strcmp(tag, "default"))
                alias_section = 0;
            else if (!strcmp(tag, "alias") && in_alias) {
                for (int s = 0; s < 3; s++) {
                    if (alias_src[0] && alias_n[s] > 0)
                        fm_add_alias_rule(FM_RULE_ALIAS_PREFER + s, alias_src, alias_lists[s], alias_n[s]);
                    fm_free_strv(alias_lists[s], alias_n[s]);
                    alias_n[s] = 0;
                }
                in_alias = false;
            } else if (!strcmp(tag, "test")) in_test = false;
            else if (!strcmp(tag, "edit")) in_edit = false;
            else if (!strcmp(tag, "match") && in_match) {
                if (match_valid_family && match_test_n > 0 && match_test_n == match_total_tests &&
                    match_has_fam_edit && match_fam_target_n > 0) {
                    struct fm_test *tests_mem = calloc((size_t)match_test_n, sizeof(*tests_mem));
                    char **targets_mem = calloc((size_t)match_fam_target_n, sizeof(*targets_mem));
                    struct fm_rule *r = (tests_mem && targets_mem) ? fm_rule_push() : NULL;
                    if (r) {
                        r->kind = FM_RULE_MATCH_FAMILY;
                        r->edit_mode = match_fam_edit_mode;
                        r->tests = tests_mem;
                        r->test_count = match_test_n;
                        memcpy(r->tests, match_tests, (size_t)match_test_n * sizeof(*tests_mem));
                        for (int i = 0; i < match_test_n; i++) match_tests[i].value = NULL;
                        r->targets = targets_mem;
                        r->target_count = match_fam_target_n;
                        memcpy(r->targets, match_fam_targets, (size_t)match_fam_target_n * sizeof(*targets_mem));
                        for (int i = 0; i < match_fam_target_n; i++) match_fam_targets[i] = NULL;
                    } else { free(tests_mem); free(targets_mem); }
                }
                for (int i = 0; i < match_test_n; i++) free(match_tests[i].value);
                fm_free_strv(match_fam_targets, match_fam_target_n);
                match_test_n = match_fam_target_n = 0;
                in_match = false;
            }
        }
    }
    for (int s = 0; s < 3; s++) fm_free_strv(alias_lists[s], alias_n[s]);
    for (int i = 0; i < match_test_n; i++) free(match_tests[i].value);
    fm_free_strv(match_fam_targets, match_fam_target_n);
}

static void fm_parse_conf_path(const char *path, int depth)
{
    struct stat st;
    if (!path || !*path || depth > FM_MAX_INCLUDE_DEPTH || stat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        if (fm_ino_add(&fm_seen_files, &fm_seen_file_count, &fm_seen_file_cap, st.st_dev, st.st_ino))
            fm_parse_conf_dir(path, depth);
        return;
    }
    if (!S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > FM_MAX_XML_SIZE ||
        !fm_ino_add(&fm_seen_files, &fm_seen_file_count, &fm_seen_file_cap, st.st_dev, st.st_ino))
        return;
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    size_t sz = (size_t)st.st_size;
    char *buf = malloc(sz + 1);
    if (buf) {
        size_t got = fread(buf, 1, sz, fp);
        buf[got] = '\0';
        fm_parse_conf_xml(buf, got, path, depth);
        free(buf);
    }
    fclose(fp);
}

static int fm_weight_from_style(const char *style, int fallback)
{
    static const struct fm_kv map[] = {
        { "extrablack", FM_WEIGHT_EXTRABLACK }, { "ultrablack", FM_WEIGHT_EXTRABLACK },
        { "extra black", FM_WEIGHT_EXTRABLACK }, { "ultra black", FM_WEIGHT_EXTRABLACK },
        { "black", FM_WEIGHT_BLACK }, { "heavy", FM_WEIGHT_BLACK },
        { "extrabold", FM_WEIGHT_EXTRABOLD }, { "ultrabold", FM_WEIGHT_EXTRABOLD },
        { "extra bold", FM_WEIGHT_EXTRABOLD }, { "ultra bold", FM_WEIGHT_EXTRABOLD },
        { "semibold", FM_WEIGHT_SEMIBOLD }, { "demibold", FM_WEIGHT_SEMIBOLD },
        { "semi bold", FM_WEIGHT_SEMIBOLD }, { "demi bold", FM_WEIGHT_SEMIBOLD },
        { "bold", FM_WEIGHT_BOLD }, { "medium", FM_WEIGHT_MEDIUM },
        { "extralight", FM_WEIGHT_EXTRALIGHT }, { "ultralight", FM_WEIGHT_EXTRALIGHT },
        { "extra light", FM_WEIGHT_EXTRALIGHT }, { "ultra light", FM_WEIGHT_EXTRALIGHT },
        { "semilight", FM_WEIGHT_DEMILIGHT }, { "demilight", FM_WEIGHT_DEMILIGHT },
        { "semi light", FM_WEIGHT_DEMILIGHT }, { "demi light", FM_WEIGHT_DEMILIGHT },
        { "light", FM_WEIGHT_LIGHT }, { "thin", FM_WEIGHT_THIN }, { "hairline", FM_WEIGHT_THIN },
        { "book", FM_WEIGHT_REGULAR }, { "regular", FM_WEIGHT_REGULAR }, { "normal", FM_WEIGHT_REGULAR }
    };
    if (!style || !*style) return fallback;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (fm_strcasestr(style, map[i].k)) return map[i].v;
    return fallback;
}

static int fm_width_from_os2(uint16_t cls)
{
    static const int map[10] = {
        FM_WIDTH_NORMAL, FM_WIDTH_ULTRACONDENSED, FM_WIDTH_EXTRACONDENSED, FM_WIDTH_CONDENSED,
        FM_WIDTH_SEMICONDENSED, FM_WIDTH_NORMAL, FM_WIDTH_SEMIEXPANDED, FM_WIDTH_EXPANDED,
        FM_WIDTH_EXTRAEXPANDED, FM_WIDTH_ULTRAEXPANDED
    };
    return (cls >= 1 && cls <= 9) ? map[cls] : FM_WIDTH_NORMAL;
}

static int fm_detect_generic(FT_Face face, const TT_OS2 *os2, const char *family)
{
    if (FT_HAS_COLOR(face)) return FM_GENERIC_EMOJI;
    if (FT_IS_FIXED_WIDTH(face)) return FM_GENERIC_MONO;
    if (os2 && os2->version != 0xFFFF) {
        if (os2->panose[3] == 9) return FM_GENERIC_MONO;
        int cls = (os2->sFamilyClass >> 8) & 0xff;
        if (cls >= 1 && cls <= 7) return FM_GENERIC_SERIF;
        if (cls == 8) return FM_GENERIC_SANS;
    }
    if (family) {
        if (fm_strcasestr(family, "mono")) return FM_GENERIC_MONO;
        if (fm_strcasestr(family, "sans")) return FM_GENERIC_SANS;
        if (fm_strcasestr(family, "serif")) return FM_GENERIC_SERIF;
    }
    return FM_GENERIC_NONE;
}

static void fm_add_family_unique(struct fm_font *f, const char *name)
{
    if (!name || !*name || f->family_count >= FM_MAX_FAMILIES) return;
    for (int i = 0; i < f->family_count; i++)
        if (!strcasecmp(f->families[i], name)) return;
    char *copy = strdup(name);
    if (copy) f->families[f->family_count++] = copy;
}

static void fm_extract_sfnt_families(FT_Face face, struct fm_font *f)
{
    FT_UInt n = FT_Get_Sfnt_Name_Count(face);
    for (FT_UInt i = 0; i < n && f->family_count < FM_MAX_FAMILIES; i++) {
        FT_SfntName sn;
        if (FT_Get_Sfnt_Name(face, i, &sn) != 0) continue;
        if (sn.name_id != TT_NAME_ID_FONT_FAMILY && sn.name_id != TT_NAME_ID_TYPOGRAPHIC_FAMILY)
            continue;
        char buf[128];
        size_t out = 0;
        if (sn.platform_id == TT_PLATFORM_MICROSOFT &&
            (sn.encoding_id == TT_MS_ID_UNICODE_CS || sn.encoding_id == TT_MS_ID_UCS_4)) {
            if (sn.language_id != TT_MS_LANGID_ENGLISH_UNITED_STATES && sn.language_id != 0) continue;
            for (FT_UInt j = 0; j + 1 < sn.string_len && out + 4 < sizeof(buf); j += 2) {
                uint16_t ch = ((uint16_t)sn.string[j] << 8) | sn.string[j + 1];
                if (!ch) break;
                if (ch >= 0xd800 && ch <= 0xdfff) continue;
                if (ch < 0x80) buf[out++] = (char)ch;
                else if (ch < 0x800) {
                    buf[out++] = (char)(0xc0 | (ch >> 6));
                    buf[out++] = (char)(0x80 | (ch & 0x3f));
                } else {
                    buf[out++] = (char)(0xe0 | (ch >> 12));
                    buf[out++] = (char)(0x80 | ((ch >> 6) & 0x3f));
                    buf[out++] = (char)(0x80 | (ch & 0x3f));
                }
            }
        } else if (sn.platform_id == TT_PLATFORM_MACINTOSH &&
                   sn.encoding_id == TT_MAC_ID_ROMAN && sn.language_id == TT_MAC_LANGID_ENGLISH) {
            for (FT_UInt j = 0; j < sn.string_len && out + 1 < sizeof(buf); j++) {
                if (!sn.string[j]) break;
                if (sn.string[j] < 0x80) buf[out++] = (char)sn.string[j];
            }
        } else continue;
        buf[out] = '\0';
        fm_trim(buf);
        if (buf[0]) fm_add_family_unique(f, buf);
    }
}

static void fm_record_face(FT_Face face, const char *path, int index,
    int weight, int slant, int width, bool variable)
{
    if (!face->family_name || !face->family_name[0] || fm_font_count >= FM_MAX_FONTS) return;
    if (fm_font_count >= fm_font_cap &&
        !fm_grow((void **)&fm_fonts, &fm_font_cap, 512, sizeof(*fm_fonts)))
        return;
    char *file = strdup(path);
    if (!file) return;
    struct fm_font *f = &fm_fonts[fm_font_count];
    memset(f, 0, sizeof(*f));
    f->file = file;
    f->index = index;
    f->weight = weight;
    f->slant = slant;
    f->width = width;
    f->color = FT_HAS_COLOR(face) != 0;
    f->variable = variable;
    f->scan_order = fm_font_count++;
    f->generic = fm_detect_generic(face, FT_Get_Sfnt_Table(face, FT_SFNT_OS2), face->family_name);
    fm_add_family_unique(f, face->family_name);
    fm_extract_sfnt_families(face, f);
}

static void fm_scan_file(FT_Library library, const char *path)
{
    FT_Face base = NULL;
    if (FT_New_Face(library, path, 0, &base) != 0 || !base) return;
    long num_faces = base->num_faces & 0xffff;
    if (num_faces < 1) num_faces = 1;
    if (num_faces > 256) num_faces = 256;

    for (long fi = 0; fi < num_faces; fi++) {
        FT_Face face = base;
        if (fi > 0) {
            face = NULL;
            if (FT_New_Face(library, path, fi, &face) != 0 || !face) continue;
        }
        const TT_OS2 *os2 = FT_Get_Sfnt_Table(face, FT_SFNT_OS2);
        bool valid_os2 = os2 && os2->version != 0xFFFF;
        int base_weight = (face->style_flags & FT_STYLE_FLAG_BOLD) ? FM_WEIGHT_BOLD : FM_WEIGHT_REGULAR;
        if (valid_os2 && os2->usWeightClass > 0)
            base_weight = os2->usWeightClass < 10 ? (int)os2->usWeightClass * 100 : (int)os2->usWeightClass;
        else
            base_weight = fm_weight_from_style(face->style_name, base_weight);
        int base_width = valid_os2 ? fm_width_from_os2(os2->usWidthClass) : FM_WIDTH_NORMAL;
        int slant = FM_SLANT_ROMAN;
        if (valid_os2 && (os2->fsSelection & 512)) slant = FM_SLANT_OBLIQUE;
        else if ((valid_os2 && (os2->fsSelection & 1)) || (face->style_flags & FT_STYLE_FLAG_ITALIC))
            slant = FM_SLANT_ITALIC;
        else if (face->style_name) {
            if (fm_strcasestr(face->style_name, "oblique") || fm_strcasestr(face->style_name, "slanted"))
                slant = FM_SLANT_OBLIQUE;
            else if (fm_strcasestr(face->style_name, "italic"))
                slant = FM_SLANT_ITALIC;
        }

        long num_instances = (face->style_flags >> 16) & 0x7fff;
        bool added_instances = false;
        FT_MM_Var *mm = NULL;
        if (num_instances > 0 && FT_Get_MM_Var(face, &mm) == 0 && mm) {
            int wght_idx = -1, wdth_idx = -1, slnt_idx = -1, ital_idx = -1;
            for (FT_UInt a = 0; a < mm->num_axis; a++) {
                FT_ULong tag = mm->axis[a].tag;
                if (tag == FT_MAKE_TAG('w', 'g', 'h', 't')) wght_idx = (int)a;
                else if (tag == FT_MAKE_TAG('w', 'd', 't', 'h')) wdth_idx = (int)a;
                else if (tag == FT_MAKE_TAG('s', 'l', 'n', 't')) slnt_idx = (int)a;
                else if (tag == FT_MAKE_TAG('i', 't', 'a', 'l')) ital_idx = (int)a;
            }
            FT_UInt lim = mm->num_namedstyles < 64 ? mm->num_namedstyles : 64;
            for (FT_UInt ns = 0; ns < lim; ns++) {
                int w = base_weight, wd = base_width, sl = slant;
                if (wght_idx >= 0) {
                    long v = mm->namedstyle[ns].coords[wght_idx] >> 16;
                    if (v >= 1 && v <= 1000) w = (int)v;
                }
                if (wdth_idx >= 0) {
                    long v = mm->namedstyle[ns].coords[wdth_idx] >> 16;
                    if (v >= 50 && v <= 200) wd = (int)v;
                }
                if (ital_idx >= 0 && (mm->namedstyle[ns].coords[ital_idx] >> 16) >= 1)
                    sl = FM_SLANT_ITALIC;
                else if (slnt_idx >= 0 && mm->namedstyle[ns].coords[slnt_idx] != 0)
                    sl = FM_SLANT_OBLIQUE;
                fm_record_face(face, path, (int)(((ns + 1) << 16) | (FT_UInt)fi), w, sl, wd, true);
                added_instances = true;
            }
            FT_Done_MM_Var(library, mm);
        }
        if (!added_instances)
            fm_record_face(face, path, (int)fi, base_weight, slant, base_width, false);
        if (fi > 0) FT_Done_Face(face);
    }
    FT_Done_Face(base);
}

static bool fm_is_font_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!strcasecmp(dot, ".ttf") || !strcasecmp(dot, ".otf") ||
                   !strcasecmp(dot, ".ttc") || !strcasecmp(dot, ".otc"));
}

static void fm_scan_dir(FT_Library library, const char *path, int depth)
{
    struct stat st;
    if (!path || !*path || depth > FM_MAX_DIR_DEPTH || stat(path, &st) != 0 || !S_ISDIR(st.st_mode) ||
        !fm_ino_add(&fm_seen_dirs, &fm_seen_dir_count, &fm_seen_dir_cap, st.st_dev, st.st_ino))
        return;
    struct dirent **namelist = NULL;
    int n = scandir(path, &namelist, NULL, alphasort);
    if (n < 0) return;
    for (int i = 0; i < n; i++) {
        const char *name = namelist[i]->d_name;
        if (name[0] != '.') {
            char child[PATH_MAX];
            struct stat cst;
            int cn = snprintf(child, sizeof(child), "%s/%s", path, name);
            if (cn > 0 && (size_t)cn < sizeof(child) && stat(child, &cst) == 0) {
                if (S_ISDIR(cst.st_mode)) fm_scan_dir(library, child, depth + 1);
                else if (S_ISREG(cst.st_mode) && fm_is_font_ext(name)) fm_scan_file(library, child);
            }
        }
        free(namelist[i]);
    }
    free(namelist);
}

static void fm_apply_track(const struct fm_render_track *tr)
{
    if (tr->set & FM_SET_AA) fm_effective_render.antialias = tr->cfg.antialias;
    if (tr->set & FM_SET_HINT) fm_effective_render.hinting = tr->cfg.hinting;
    if (tr->set & FM_SET_AUTOHINT) fm_effective_render.autohint = tr->cfg.autohint;
    if (tr->set & FM_SET_BITMAP) fm_effective_render.embedded_bitmap = tr->cfg.embedded_bitmap;
    if (tr->set & FM_SET_HSTYLE) fm_effective_render.hint_style = tr->cfg.hint_style;
    if (tr->set & FM_SET_RGBA) fm_effective_render.rgba = tr->cfg.rgba;
    if (tr->set & FM_SET_LCD) fm_effective_render.lcd_filter = tr->cfg.lcd_filter;
}

void fm_init(FT_Library library)
{
    if (fm_ready || !library) return;
    fm_ready = true;

    const char *fc_file = getenv("FONTCONFIG_FILE");
    char buf[PATH_MAX];
    if (fc_file && *fc_file) fm_parse_conf_path(fc_file, 0);
    else {
        struct stat st;
        if (stat("/etc/fonts/fonts.conf", &st) == 0) fm_parse_conf_path("/etc/fonts/fonts.conf", 0);
        else if (fm_resolve_path("fontconfig/fonts.conf", "xdg", NULL, true, buf, sizeof(buf)))
            fm_parse_conf_path(buf, 0);
    }

    if (fm_resolve_path("fonts", "xdg", NULL, false, buf, sizeof(buf))) fm_add_dir(buf);
    const char *home = getenv("HOME");
    if (home && *home) {
        int hn = snprintf(buf, sizeof(buf), "%s/.fonts", home);
        if (hn > 0 && (size_t)hn < sizeof(buf)) fm_add_dir(buf);
    }
    static const char *const sys_dirs[] = {
        "/run/current-system/sw/share/X11/fonts", "/run/current-system/sw/share/fonts",
        "/usr/local/share/fonts", "/usr/share/fonts"
    };
    for (size_t i = 0; i < sizeof(sys_dirs) / sizeof(sys_dirs[0]); i++) fm_add_dir(sys_dirs[i]);

    char *sans_t[] = { "DejaVu Sans", "Liberation Sans", "Noto Sans", "FreeSans", "Arial" };
    char *serif_t[] = { "DejaVu Serif", "Liberation Serif", "Noto Serif", "FreeSerif", "Times New Roman" };
    char *mono_t[] = { "DejaVu Sans Mono", "Liberation Mono", "Noto Sans Mono", "FreeMono", "Courier New" };
    char *emoji_t[] = { "Noto Color Emoji", "Twemoji", "EmojiOne Color" };
    fm_add_alias_rule(FM_RULE_ALIAS_ACCEPT, "sans-serif", sans_t, 5);
    fm_add_alias_rule(FM_RULE_ALIAS_ACCEPT, "serif", serif_t, 5);
    fm_add_alias_rule(FM_RULE_ALIAS_ACCEPT, "monospace", mono_t, 5);
    fm_add_alias_rule(FM_RULE_ALIAS_ACCEPT, "emoji", emoji_t, 3);

    fm_effective_render = (struct fm_render_cfg){
        .antialias = true, .hinting = true, .hint_style = FM_HINT_FULL,
        .rgba = FM_RGBA_UNKNOWN, .lcd_filter = FM_LCD_DEFAULT
    };
    fm_apply_track(&fm_pattern_render);
    fm_apply_track(&fm_font_render);

    for (int i = 0; i < fm_dir_count; i++) { fm_scan_dir(library, fm_dirs[i], 0); free(fm_dirs[i]); }
    free(fm_dirs); fm_dirs = NULL; fm_dir_count = fm_dir_cap = 0;
    free(fm_seen_files); fm_seen_files = NULL; fm_seen_file_count = fm_seen_file_cap = 0;
    free(fm_seen_dirs); fm_seen_dirs = NULL; fm_seen_dir_count = fm_seen_dir_cap = 0;
    if (fm_rule_count > 0 && fm_rule_cap > fm_rule_count) {
        struct fm_rule *s = realloc(fm_rules, (size_t)fm_rule_count * sizeof(*s));
        if (s) { fm_rules = s; fm_rule_cap = fm_rule_count; }
    }
    if (fm_font_count > 0 && fm_font_cap > fm_font_count) {
        struct fm_font *s = realloc(fm_fonts, (size_t)fm_font_count * sizeof(*s));
        if (s) { fm_fonts = s; fm_font_cap = fm_font_count; }
    }
}

static int fm_flist_find(char *const *list, int count, const char *val)
{
    for (int i = 0; i < count; i++)
        if (!strcasecmp(list[i], val)) return i;
    return -1;
}

static void fm_flist_insert(char **list, int *count, int pos, char *const *vals, int nvals)
{
    if (pos < 0) pos = 0;
    if (pos > *count) pos = *count;
    for (int i = 0; i < nvals && *count < FM_MAX_EXPAND; i++) {
        if (!vals[i] || !*vals[i] || fm_flist_find(list, *count, vals[i]) >= 0) continue;
        char *dup = strdup(vals[i]);
        if (!dup) continue;
        memmove(list + pos + 1, list + pos, (size_t)(*count - pos) * sizeof(*list));
        list[pos++] = dup;
        (*count)++;
    }
}

static bool fm_test_eval(const struct fm_test *t, char *const *list, int count, int *match_idx)
{
    bool all_ok = true;
    int first_hit = -1;
    for (int i = 0; i < count; i++) {
        bool hit = (t->cmp == FM_CMP_EQ) ? !strcasecmp(list[i], t->value)
                 : (t->cmp == FM_CMP_NOT_EQ) ? strcasecmp(list[i], t->value) != 0
                 : (t->cmp == FM_CMP_CONTAINS) ? fm_strcasestr(list[i], t->value)
                 : !fm_strcasestr(list[i], t->value);
        if (hit && first_hit < 0) first_hit = i;
        if (!hit) all_ok = false;
    }
    if (t->qual == FM_QUAL_ALL) return all_ok;
    if (first_hit < 0) return false;
    if (match_idx && *match_idx < 0 && (t->cmp == FM_CMP_EQ || t->cmp == FM_CMP_CONTAINS))
        *match_idx = first_hit;
    return true;
}

static void fm_expand_families(const char *families_csv, char **out, int *out_count)
{
    *out_count = 0;
    char copy[256], *save = NULL;
    fm_copy_str(copy, sizeof(copy), families_csv && *families_csv ? families_csv : "sans");
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        fm_trim(tok);
        if (!*tok || *out_count >= FM_MAX_EXPAND) continue;
        if (!strcasecmp(tok, "sans") || !strcasecmp(tok, "sans serif")) tok = "sans-serif";
        else if (!strcasecmp(tok, "mono")) tok = "monospace";
        else if (!strcasecmp(tok, "system ui")) tok = "system-ui";
        if (fm_flist_find(out, *out_count, tok) < 0) {
            char *dup = strdup(tok);
            if (dup) out[(*out_count)++] = dup;
        }
    }
    if (!*out_count) {
        char *dup = strdup("sans-serif");
        if (dup) out[(*out_count)++] = dup;
    }

    for (int r = 0; r < fm_rule_count; r++) {
        const struct fm_rule *rule = &fm_rules[r];
        if (rule->kind != FM_RULE_MATCH_FAMILY) {
            int idx = fm_flist_find(out, *out_count, rule->src);
            if (idx < 0) continue;
            int pos = rule->kind == FM_RULE_ALIAS_PREFER ? idx
                    : rule->kind == FM_RULE_ALIAS_ACCEPT ? idx + 1 : *out_count;
            fm_flist_insert(out, out_count, pos, rule->targets, rule->target_count);
            continue;
        }
        int hit_idx = -1;
        bool ok = true;
        for (int t = 0; t < rule->test_count && ok; t++)
            ok = fm_test_eval(&rule->tests[t], out, *out_count, &hit_idx);
        if (!ok) continue;
        if (hit_idx < 0) hit_idx = 0;
        if (rule->edit_mode == FM_EDIT_ASSIGN && hit_idx < *out_count && rule->target_count > 0) {
            char *dup = strdup(rule->targets[0]);
            if (dup) {
                free(out[hit_idx]);
                out[hit_idx] = dup;
                if (rule->target_count > 1)
                    fm_flist_insert(out, out_count, hit_idx + 1, rule->targets + 1, rule->target_count - 1);
            }
        } else {
            int pos = rule->edit_mode == FM_EDIT_PREPEND_FIRST ? 0
                    : rule->edit_mode == FM_EDIT_PREPEND ? hit_idx
                    : rule->edit_mode == FM_EDIT_APPEND ? hit_idx + 1 : *out_count;
            fm_flist_insert(out, out_count, pos, rule->targets, rule->target_count);
        }
    }

    if (fm_flist_find(out, *out_count, "sans-serif") < 0 &&
        fm_flist_find(out, *out_count, "serif") < 0 &&
        fm_flist_find(out, *out_count, "monospace") < 0) {
        char *fb[] = { "sans-serif" };
        fm_flist_insert(out, out_count, *out_count, fb, 1);
    }
}

struct fm_scored { struct fm_font *font; int fam_rank, width_diff, slant_diff, weight_diff, var_pen, order; };

static int fm_scored_cmp(const void *a, const void *b)
{
    const struct fm_scored *sa = a, *sb = b;
    if (sa->fam_rank != sb->fam_rank) return sa->fam_rank - sb->fam_rank;
    if (sa->width_diff != sb->width_diff) return sa->width_diff - sb->width_diff;
    if (sa->slant_diff != sb->slant_diff) return sa->slant_diff - sb->slant_diff;
    if (sa->weight_diff != sb->weight_diff) return sa->weight_diff - sb->weight_diff;
    if (sa->var_pen != sb->var_pen) return sa->var_pen - sb->var_pen;
    return sa->order - sb->order;
}

static int fm_font_family_rank(const struct fm_font *font, char *const *wants, const size_t *wlens,
    int want_n, int want_generic)
{
    int best = 10000;
    for (int w = 0; w < want_n; w++) {
        for (int j = 0; j < font->family_count; j++) {
            const char *fn = font->families[j];
            if (!strcasecmp(fn, wants[w])) { if (w < best) best = w; }
            else if (best > 2000 + w && !strncasecmp(fn, wants[w], wlens[w]) && fn[wlens[w]] == ' ')
                best = 2000 + w;
        }
        if (best == w) break;
    }
    if (best < 10000) return best;
    return (want_generic != FM_GENERIC_NONE && font->generic == want_generic) ? 5000 : 10000;
}

struct fm_list *fm_match(FT_Library library, const char *families_csv,
    int weight, int slant, int width)
{
    fm_init(library);
    if (fm_font_count <= 0) return NULL;

    char *wants[FM_MAX_EXPAND];
    size_t wlens[FM_MAX_EXPAND];
    int want_n = 0, want_generic = FM_GENERIC_NONE;
    fm_expand_families(families_csv, wants, &want_n);
    for (int i = 0; i < want_n; i++) {
        wlens[i] = strlen(wants[i]);
        if (want_generic == FM_GENERIC_NONE) {
            if (!strcasecmp(wants[i], "monospace")) want_generic = FM_GENERIC_MONO;
            else if (!strcasecmp(wants[i], "serif")) want_generic = FM_GENERIC_SERIF;
            else if (!strcasecmp(wants[i], "sans-serif")) want_generic = FM_GENERIC_SANS;
            else if (!strcasecmp(wants[i], "emoji")) want_generic = FM_GENERIC_EMOJI;
        }
    }

    struct fm_scored *scored = calloc((size_t)fm_font_count, sizeof(*scored));
    if (!scored) { fm_free_strv(wants, want_n); return NULL; }
    for (int i = 0; i < fm_font_count; i++) {
        struct fm_font *f = &fm_fonts[i];
        scored[i] = (struct fm_scored){
            .font = f,
            .fam_rank = fm_font_family_rank(f, wants, wlens, want_n, want_generic),
            .width_diff = abs(f->width - width),
            .slant_diff = f->slant == slant ? 0 : (f->slant != FM_SLANT_ROMAN && slant != FM_SLANT_ROMAN) ? 10 : 100,
            .weight_diff = abs(f->weight - weight),
            .var_pen = f->variable ? 1 : 0,
            .order = f->scan_order
        };
    }
    qsort(scored, (size_t)fm_font_count, sizeof(*scored), fm_scored_cmp);
    fm_free_strv(wants, want_n);

    struct fm_list *list = calloc(1, sizeof(*list));
    if (!list) { free(scored); return NULL; }
    list->render = fm_effective_render;
    list->entries = calloc((size_t)fm_font_count, sizeof(*list->entries));
    if (!list->entries) { free(list); free(scored); return NULL; }

    int out_n = 0;
    for (int i = 0; i < fm_font_count; i++) {
        struct fm_font *f = scored[i].font;
        const char *primary = f->family_count > 0 ? f->families[0] : "";
        bool dup = false;
        for (int j = 0; j < out_n; j++) {
            const char *prev = list->entries[j].font->family_count > 0
                ? list->entries[j].font->families[0] : "";
            if (!strcasecmp(primary, prev)) { dup = true; break; }
        }
        if (dup) continue;
        list->entries[out_n++] = (struct fm_entry){
            .file = f->file, .index = f->index, .weight = f->weight, .slant = f->slant,
            .width = f->width, .embolden = (f->weight <= FM_WEIGHT_MEDIUM && weight >= FM_WEIGHT_BOLD),
            .oblique = (f->slant == FM_SLANT_ROMAN && slant != FM_SLANT_ROMAN), .font = f
        };
    }
    list->count = out_n;
    free(scored);
    return list;
}

void fm_list_free(struct fm_list *list)
{
    if (!list) return;
    free(list->entries);
    free(list);
}

static void fm_load_ranges(FT_Library library, struct fm_font *font)
{
    font->ranges_loaded = true;
    FT_Face face = NULL;
    if (!library || !font->file || FT_New_Face(library, font->file, font->index, &face) != 0 || !face)
        return;
    if (!face->charmap) FT_Select_Charmap(face, FT_ENCODING_UNICODE);
    int cap = 0;
    FT_UInt gindex = 0;
    for (FT_ULong cp = FT_Get_First_Char(face, &gindex); gindex != 0; cp = FT_Get_Next_Char(face, cp, &gindex)) {
        uint32_t u = (uint32_t)cp;
        if (font->range_count > 0 && u <= font->ranges[font->range_count - 1].hi) continue;
        if (font->range_count > 0 && font->ranges[font->range_count - 1].hi + 1 == u)
            font->ranges[font->range_count - 1].hi = u;
        else {
            if (font->range_count >= cap && !fm_grow((void **)&font->ranges, &cap, 32, sizeof(*font->ranges)))
                break;
            font->ranges[font->range_count++] = (struct fm_range){ u, u };
        }
    }
    FT_Done_Face(face);
}

bool fm_font_has_char(FT_Library library, struct fm_font *font, uint32_t cp)
{
    if (!font) return false;
    if (!font->ranges_loaded) fm_load_ranges(library, font);
    int lo = 0, hi = font->range_count - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (cp < font->ranges[mid].lo) hi = mid - 1;
        else if (cp > font->ranges[mid].hi) lo = mid + 1;
        else return true;
    }
    return false;
}
