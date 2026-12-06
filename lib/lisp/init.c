#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <unistd.h>

#include "lisp-internal.h"

static void *alloc_anon(size_t bytes)
{
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

static void init_region(struct lisp_region *region, int kind, const char *name)
{
    memset(region, 0, sizeof(*region));
    region->kind = kind;
    region->in_use = true;
    region->first = UINT32_MAX;
    region->last = UINT32_MAX;
    snprintf(region->name, sizeof(region->name), "%s", name);
}

static void define_constant(const char *name, lisp_value value)
{
    struct lisp_symbol *sym = symbol_intern(PKG_TOMOE, name, strlen(name), false);
    sym->value = value;
    sym->h.flags |= SYM_CONSTANT | SYM_VISIBLE;
}

int init_symbols(void)
{
    lisp.sym_nil = symbol_intern(PKG_SYSTEM, "NIL", 3, false);
    lisp.sym_nil->value = VAL(lisp.sym_nil);
    lisp.sym_nil->h.flags |= SYM_CONSTANT | SYM_SPECIAL | SYM_VISIBLE;
    lisp.sym_t = symbol_intern(PKG_SYSTEM, "T", 1, false);
    lisp.sym_t->value = VAL(lisp.sym_t);
    lisp.sym_t->h.flags |= SYM_CONSTANT | SYM_SPECIAL | SYM_VISIBLE;
    lisp.sym_unbound = symbol_intern(PKG_SYSTEM, "UNBOUND", 7, false);

    lisp.sym_quote = symbol_intern(PKG_TOMOE, "QUOTE", 5, false);
    lisp.sym_function = symbol_intern(PKG_TOMOE, "FUNCTION", 8, false);
    lisp.sym_quasiquote = symbol_intern(PKG_TOMOE, "QUASIQUOTE", 10, false);
    lisp.sym_unquote = symbol_intern(PKG_TOMOE, "UNQUOTE", 7, false);
    lisp.sym_unquote_splicing = symbol_intern(PKG_TOMOE, "UNQUOTE-SPLICING", 16, false);
    lisp.sym_rest = symbol_intern(PKG_TOMOE, "&REST", 5, false);
    lisp.sym_optional = symbol_intern(PKG_TOMOE, "&OPTIONAL", 9, false);
    lisp.sym_key = symbol_intern(PKG_TOMOE, "&KEY", 4, false);
    lisp.sym_allow_other_keys = symbol_intern(PKG_TOMOE, "&ALLOW-OTHER-KEYS", 17, false);
    lisp.sym_aux = symbol_intern(PKG_TOMOE, "&AUX", 4, false);
    lisp.sym_body = symbol_intern(PKG_TOMOE, "&BODY", 5, false);
    lisp.sym_whole = symbol_intern(PKG_TOMOE, "&WHOLE", 6, false);
    lisp.sym_environment = symbol_intern(PKG_TOMOE, "&ENVIRONMENT", 12, false);
    lisp.sym_otherwise = symbol_intern(PKG_TOMOE, "OTHERWISE", 9, false);
    lisp.sym_error = symbol_intern(PKG_TOMOE, "ERROR", 5, false);
    lisp.sym_otherwise->h.flags |= SYM_VISIBLE;
    struct lisp_symbol *list_keywords[] = {
        lisp.sym_rest, lisp.sym_optional, lisp.sym_key, lisp.sym_allow_other_keys,
        lisp.sym_aux, lisp.sym_body, lisp.sym_whole, lisp.sym_environment
    };
    for (size_t i = 0; i < sizeof(list_keywords) / sizeof(list_keywords[0]); i++)
        list_keywords[i]->h.flags |= SYM_VISIBLE;

    lisp.sym_keyword_test = symbol_intern(PKG_KEYWORD, "TEST", 4, false);
    lisp.sym_keyword_key = symbol_intern(PKG_KEYWORD, "KEY", 3, false);
    lisp.sym_keyword_initial_element = symbol_intern(PKG_KEYWORD, "INITIAL-ELEMENT", 15, false);
    lisp.sym_keyword_start = symbol_intern(PKG_KEYWORD, "START", 5, false);
    lisp.sym_keyword_end = symbol_intern(PKG_KEYWORD, "END", 3, false);
    lisp.sym_keyword_from_end = symbol_intern(PKG_KEYWORD, "FROM-END", 8, false);
    lisp.sym_keyword_radix = symbol_intern(PKG_KEYWORD, "RADIX", 5, false);
    lisp.sym_keyword_junk_allowed = symbol_intern(PKG_KEYWORD, "JUNK-ALLOWED", 12, false);
    lisp.sym_keyword_start2 = symbol_intern(PKG_KEYWORD, "START2", 6, false);
    lisp.sym_keyword_end2 = symbol_intern(PKG_KEYWORD, "END2", 4, false);
    lisp.sym_keyword_initial_value = symbol_intern(PKG_KEYWORD, "INITIAL-VALUE", 13, false);
    lisp.sym_keyword_test_not = symbol_intern(PKG_KEYWORD, "TEST-NOT", 8, false);
    struct lisp_symbol *keywords[] = {
        lisp.sym_keyword_test, lisp.sym_keyword_key, lisp.sym_keyword_initial_element,
        lisp.sym_keyword_start, lisp.sym_keyword_end, lisp.sym_keyword_from_end,
        lisp.sym_keyword_radix, lisp.sym_keyword_junk_allowed, lisp.sym_keyword_start2,
        lisp.sym_keyword_end2, lisp.sym_keyword_initial_value, lisp.sym_keyword_test_not
    };
    for (size_t i = 0; i < sizeof(keywords) / sizeof(keywords[0]); i++) {
        keywords[i]->h.flags |= SYM_KEYWORD | SYM_CONSTANT;
        keywords[i]->value = VAL(keywords[i]);
    }
    return 0;
}

struct prim_entry {
    const char *name;
    lisp_primitive fn;
    int min_args, max_args;
    uint8_t kind;
    void (*hook)(void);
};

#define PRIM_B(n, f, a, b) { n, builtin_##f, a, b, 0, NULL },
#define PRIM_I(n, f, a, b) { n, builtin_##f, a, b, 1, NULL },
#define PRIM_S(n, id) { n, NULL, id, 0, 2, NULL },
#define PRIM_H(f) { NULL, NULL, 0, 0, 3, f },
static const struct prim_entry prim_table[] = { LISP_PRIMITIVES(PRIM_B, PRIM_I, PRIM_S, PRIM_H) };

int init_primitives(void)
{
    for (size_t i = 0; i < sizeof(prim_table) / sizeof(prim_table[0]); i++) {
        const struct prim_entry *e = &prim_table[i];
        if (e->kind == 0)
            lisp_register_builtin(e->name, e->fn, e->min_args, e->max_args);
        else if (e->kind == 1)
            lisp_register_internal(e->name, e->fn, e->min_args, e->max_args);
        else if (e->kind == 2)
            lisp_register_special(e->name, e->min_args);
        else
            e->hook();
    }
    return 0;
}

int lisp_init(size_t region_bytes)
{
    if (lisp.initialised)
        return 0;
    memset(&lisp, 0, sizeof(lisp));
    void *reservation = mmap(NULL, LISP_RESERVE_BYTES, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (reservation == MAP_FAILED)
        return -1;
    lisp.symbols = alloc_anon(LISP_MAX_SYMBOLS * sizeof(struct lisp_symbol));
    lisp.name_pool = alloc_anon(LISP_NAME_POOL);
    lisp.ctl = alloc_anon(LISP_MAX_CTL * sizeof(struct lisp_ctl));
    lisp.regions = calloc(LISP_MAX_REGIONS, sizeof(struct lisp_region));
    lisp.packages = calloc(LISP_MAX_PACKAGES, sizeof(struct lisp_package));
    lisp.blocks = calloc(LISP_MAX_BLOCKS, sizeof(struct lisp_block));
    lisp.intern_cap = 4096u;
    lisp.intern_table = calloc(lisp.intern_cap, sizeof(uint32_t));
    if (!lisp.symbols || !lisp.name_pool || !lisp.ctl || !lisp.regions ||
        !lisp.packages || !lisp.blocks || !lisp.intern_table) {
        lisp.cache_reservation = reservation;
        lisp.initialised = true;
        lisp_shutdown();
        return -1;
    }
    lisp.region_limit = region_bytes ? region_bytes : (size_t)LISP_BLOCK_SIZE * 16;
    if (lisp.region_limit > LISP_RESERVE_BYTES)
        lisp.region_limit = LISP_RESERVE_BYTES;
    heap_set_reservation(reservation);
    heap_reset_blocks();
    init_region(&lisp.arena, REG_ARENA, "<arena>");
    init_region(&lisp.system, REG_GENERATION, "<system>");
    lisp.cur_region = &lisp.arena;
    struct lisp_package *packages = lisp.packages;
    const char *names[4] = { "SYSTEM", "KEYWORD", "TOMOE", "TOMOE-USER" };
    for (uint32_t i = 0; i < 4; i++) {
        packages[i].used = true;
        snprintf(packages[i].name, sizeof(packages[i].name), "%s", names[i]);
        packages[i].nickname[0] = '\0';
        packages[i].symbols = NIL_VAL;
        packages[i].export_count = 0;
    }
    lisp.cur_package = PKG_TOMOE;
    lisp.rng_state = (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 32) ^ 0x9e3779b97f4a7c15ull;
    if (lisp.rng_state == 0)
        lisp.rng_state = 1;
    lisp.cur_region = &lisp.system;
    lisp_vm_init();
    init_symbols();
    init_primitives();
    define_constant("PI", make_double(3.14159265358979323846));
    define_constant("INTERNAL-TIME-UNITS-PER-SECOND", make_int(1000000));
    define_constant("MOST-POSITIVE-FIXNUM", make_int(INT64_C(4611686018427387903)));
    lisp.oom_condition = make_condition_obj("lisp heap limit reached");
    lisp.cur_region = &lisp.arena;
    lisp.initialised = true;
    lisp.mv_count = 0;
    lisp.ctl_top = 0;
    lisp_vm_reset();
    lisp.cache_reservation = reservation;
    return 0;
}

void lisp_shutdown(void)
{
    if (!lisp.initialised)
        return;
    if (lisp.cache_reservation) {
        munmap(lisp.cache_reservation, LISP_RESERVE_BYTES);
        lisp.cache_reservation = NULL;
    }
    if (lisp.symbols) {
        munmap(lisp.symbols, LISP_MAX_SYMBOLS * sizeof(struct lisp_symbol));
        lisp.symbols = NULL;
    }
    if (lisp.name_pool) {
        munmap(lisp.name_pool, LISP_NAME_POOL);
        lisp.name_pool = NULL;
    }
    if (lisp.ctl) {
        munmap(lisp.ctl, LISP_MAX_CTL * sizeof(struct lisp_ctl));
        lisp.ctl = NULL;
    }
    free(lisp.regions);
    lisp.regions = NULL;
    free(lisp.packages);
    lisp.packages = NULL;
    free(lisp.blocks);
    lisp.blocks = NULL;
    free(lisp.intern_table);
    lisp.intern_table = NULL;
    lisp.intern_cap = 0;
    heap_shutdown();
    lisp_vm_shutdown();
    lisp.initialised = false;
}

int lisp_set_region_limit(size_t region_bytes)
{
    if (!lisp.initialised)
        return -1;
    if (region_bytes < lisp.heap_used || region_bytes > LISP_RESERVE_BYTES)
        return -1;
    lisp.region_limit = region_bytes;
    return 0;
}

void lisp_heap_stats(struct lisp_heap_stats *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->region_bytes = lisp.region_limit;
    out->heap_bytes = lisp.heap_used;
    out->arena_peak = lisp.arena_peak;
    out->persistent_used = lisp.persistent_used;
    out->persistent_high_water = lisp.persistent_high_water;
    out->arena_used = lisp.arena.used;
    out->arena_high_water = lisp.arena.high_water;
    uint64_t generations = 0;
    for (struct lisp_region *gen = lisp.generations; gen; gen = gen->next) {
        generations++;
        out->generation_bytes += gen->used;
    }
    out->generations = generations;
    out->reclaim_count = lisp.reclaim_count;
    out->reclaim_longest_us = lisp.reclaim_longest_us;
    out->steps_last = lisp.steps_total_last;
    out->budget_failures = lisp.budget_failures;
}

lisp_value lisp_nil(void) { return NIL_VAL; }
lisp_value lisp_t(void) { return T_VAL; }
lisp_value lisp_bool(bool value) { return value ? T_VAL : NIL_VAL; }
lisp_value lisp_int(int64_t value) { return make_int(value); }

lisp_value lisp_uint(uint64_t value)
{
    if (value <= (uint64_t)INT64_MAX)
        return make_int((int64_t)value);
    return make_double((double)value);
}

lisp_value lisp_double(double value) { return make_double(value); }
lisp_value lisp_string(const char *text, size_t length) { return make_string_len(text, length); }
lisp_value lisp_cstring(const char *text) { return make_string_len(text, strlen(text)); }

lisp_value lisp_keyword(const char *name)
{
    if (name[0] == ':')
        name++;
    size_t len = strlen(name);
    char buffer[256];
    if (len >= sizeof(buffer))
        len = sizeof(buffer) - 1;
    for (size_t i = 0; i < len; i++)
        buffer[i] = (char)toupper((unsigned char)name[i]);
    buffer[len] = '\0';
    struct lisp_symbol *sym = symbol_intern(PKG_KEYWORD, buffer, len, false);
    sym->h.flags |= SYM_KEYWORD | SYM_CONSTANT;
    sym->value = VAL(sym);
    return VAL(sym);
}

lisp_value lisp_cons(lisp_value car, lisp_value cdr) { return cons(car, cdr); }
void lisp_set_cdr(lisp_value cell, lisp_value value) { CDR(cell) = heap_store(OBJ(cell), value); }

lisp_value lisp_list(int count, ...)
{
    lisp_value items[64];
    int n = count > 64 ? 64 : count;
    va_list ap;
    va_start(ap, count);
    for (int i = 0; i < n; i++)
        items[i] = va_arg(ap, lisp_value);
    va_end(ap);
    return list_from_array(n, items);
}

lisp_value lisp_nreverse(lisp_value list) { return builtin_nreverse(1, &list); }

bool lisp_nilp(lisp_value value) { return nilp(value); }
bool lisp_consp(lisp_value value) { return consp(value); }
bool lisp_intp(lisp_value value) { return intp(value); }
bool lisp_doublep(lisp_value value) { return doublep(value); }
bool lisp_numberp(lisp_value value) { return numberp(value); }
bool lisp_stringp(lisp_value value) { return stringp(value); }
bool lisp_keywordp(lisp_value value) { return symbol_is_keyword(value); }
bool lisp_symbolp(lisp_value value) { return symbolp(value); }

lisp_value lisp_car(lisp_value value) { return nilp(value) ? NIL_VAL : consp(value) ? CAR(value) : NIL_VAL; }
lisp_value lisp_cdr(lisp_value value) { return nilp(value) ? NIL_VAL : consp(value) ? CDR(value) : NIL_VAL; }

int64_t lisp_get_int(lisp_value value)
{
    if (intp(value))
        return INTVAL(value);
    if (doublep(value))
        return (int64_t)DBLVAL(value);
    if (ratiop(value))
        return PTR(value, lisp_ratio)->num / PTR(value, lisp_ratio)->den;
    return 0;
}

uint64_t lisp_get_uint(lisp_value value)
{
    if (intp(value))
        return (uint64_t)INTVAL(value);
    if (doublep(value))
        return (uint64_t)DBLVAL(value);
    return 0;
}

double lisp_get_double(lisp_value value) { return numberp(value) ? number_to_double(value) : 0.0; }

const char *lisp_get_string(lisp_value value, size_t *length)
{
    if (!stringp(value))
        return NULL;
    if (length)
        *length = PTR(value, lisp_string)->byte_len;
    return PTR(value, lisp_string)->data;
}

const char *lisp_symbol_name(lisp_value value)
{
    if (!symbolp(value))
        return "";
    return SYM(value)->name;
}

lisp_value lisp_getf(lisp_value plist, const char *keyword)
{
    lisp_value key = lisp_keyword(keyword);
    for (; consp(plist) && consp(CDR(plist)); plist = CDR(CDR(plist)))
        if (CAR(plist) == key)
            return CAR(CDR(plist));
    return NIL_VAL;
}

bool lisp_eq_keyword(lisp_value value, const char *keyword)
{
    if (!symbolp(value) || !(SYM(value)->h.flags & SYM_KEYWORD))
        return false;
    if (keyword[0] == ':')
        keyword++;
    size_t len = strlen(keyword);
    if (len != SYM(value)->name_len)
        return false;
    for (size_t i = 0; i < len; i++)
        if (toupper((unsigned char)keyword[i]) != (unsigned char)SYM(value)->name[i])
            return false;
    return true;
}

size_t lisp_print(lisp_value value, bool readably, char *buffer, size_t size)
{
    struct lisp_buf buf;
    buf_init(&buf, buffer, size);
    print_value(value, readably, &buf);
    return buf.len;
}

void lisp_define_primitive(const char *name, lisp_primitive fn, int min_args, int max_args)
{
    lisp_register_builtin(name, fn, min_args, max_args);
}
